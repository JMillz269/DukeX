/*
 * Geforce NV2A PGRAPH Metal Renderer
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_RENDERER_H
#define HW_XBOX_NV2A_PGRAPH_MTL_RENDERER_H

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/queue.h"
#include "hw/hw.h"
#include "hw/xbox/nv2a/nv2a_int.h"
#include "hw/xbox/nv2a/pgraph/prim_rewrite.h"
#include "hw/xbox/nv2a/pgraph/texture.h"
#include "hw/xbox/nv2a/pgraph/glsl/shaders.h"
#include "backend.h"
#include "translate.h"

/* A color render target in guest video memory and its GPU copy. */
typedef struct MtlSurface {
    QTAILQ_ENTRY(MtlSurface) entry;

    hwaddr vram_addr;
    size_t size;
    unsigned int width, height, pitch, bytes_per_pixel;
    MtlImageFormat format;

    bool swizzled; /* Layout in video memory; pitch is then width * bpp */
    uint64_t write_seq; /* When the guest last wrote it */
    bool uniform; /* One clear color all over, so either layout reads the same */
    float clear_color[4]; /* That color, while uniform */
    uint64_t retired_flip; /* Frame whose commands hold the write back */
    bool draw_dirty;       /* The GPU copy is newer than video memory */
    bool upload_pending;   /* Video memory is newer than the GPU copy */
    bool download_pending; /* The CPU is waiting for video memory */
    bool incomplete; /* A draw into it was left out: its shader is not built */
    int frame_time;

    MtlImage *image;
    /*
     * The image this target used at its other resolution scale, for a layout
     * change back (rescale_surface). Contents are stale.
     */
    MtlImage *other_scale;
    MemAccessCallback *access_cb;
} MtlSurface;

/* How a texture reads a depth buffer (see mtl_image_pack_depth) */
typedef enum MtlDepthPack {
    MTL_DEPTH_PACK_BYTES,   /* A8R8G8B8: the bytes of Z24S8 words */
    MTL_DEPTH_PACK_WORDS,   /* X8_Y24: Z24S8 words, for shadow maps */
    MTL_DEPTH_PACK_FIXED16, /* Y16: Z16, for shadow maps */
    MTL_DEPTH_PACKS,
} MtlDepthPack;

/*
 * A depth/stencil buffer. It is drawn on the GPU and written back to video
 * memory (packed as the guest stores it) when something else reads there.
 */
typedef struct MtlDepthSurface {
    QTAILQ_ENTRY(MtlDepthSurface) entry;

    hwaddr vram_addr;
    size_t size; /* Of video memory: pitch * height */
    unsigned int width, height, pitch;
    int frame_time;
    MtlImage *image;
    bool z24s8;
    bool float_depth;      /* Drawn with the float encoding (z_format) */
    bool swizzled;         /* Layout in video memory */
    uint64_t write_seq;    /* When the guest last wrote it */
    bool draw_dirty;       /* The GPU copy is newer than video memory */
    bool download_pending; /* The CPU is waiting for video memory */
    bool cpu_write_noted;
    bool holds_w; /* Stores depth as pgraph_glsl_w_depth() describes */
    bool mixed; /* Was used with z and w between two clears */
    bool uniform; /* All of it still has the value it was cleared to */
    bool tested; /* A depth test used it since it was last cleared */
    float clear_value; /* While uniform: z / zmax */
    MemAccessCallback *access_cb;
    MtlImage *writeback;   /* Packed for storing to video memory */
    unsigned int writeback_width, writeback_height;
    /* For sampling it as a texture, by MtlDepthPack */
    MtlImage *packed[MTL_DEPTH_PACKS];
    uint64_t packed_seq[MTL_DEPTH_PACKS]; /* The contents each one holds */
} MtlDepthSurface;

/* A built shader and where its uniforms go */
#define MTL_MAX_UNIFORM_GAPS 8

typedef struct MtlGuestShader {
    MtlShader *shader; /* NULL if it could not be built */
    MtlShaderLayout layout;
    int locs[MTL_MAX_UNIFORMS];
    /* Parts of the uniform block that copying the uniforms leaves unset */
    struct {
        uint32_t offset, size;
    } gaps[MTL_MAX_UNIFORM_GAPS];
    unsigned int num_gaps;
    bool fresh; /* Translated in this run rather than loaded from disk */
    /*
     * Set (with release order) once the fields above are final. Shaders that
     * miss the disk cache are built on the compiler thread meanwhile.
     */
    int ready;
} MtlGuestShader;

/* A render pipeline, possibly still being built on the compiler thread */
typedef struct MtlPipelineSlot {
    MtlPipeline *pipeline; /* NULL if it could not be built */
    int ready;
} MtlPipelineSlot;

typedef struct MtlCompiler MtlCompiler;

typedef struct MtlProgram {
    ShaderState state;
    MtlGuestShader *vsh, *psh; /* Owned by the shader tables */
} MtlProgram;

typedef struct MtlCachedTexture MtlCachedTexture;

/* What a texture stage currently reads */
typedef struct MtlTextureSlot {
    bool valid;
    uint64_t flip;
    unsigned int surface_generation;
    hwaddr addr;
    size_t length;
    uint8_t kind; /* MtlSamplerKind, NONE if nothing usable */
    TextureShape shape;

    MtlCachedTexture *entry; /* From video memory, or: */
    /*
     * Mip levels that are render targets: copied into entry's texture on the
     * GPU instead of being written back to memory and read from there.
     */
#define MTL_COMPOSITE_LEVELS 16
    MtlSurface *composite[MTL_COMPOSITE_LEVELS];
    unsigned int composite_levels;
    MtlSurface *surface;     /* a render target */
    MtlDepthSurface *depth;  /* or a depth buffer */
    /*
     * The scale of that render target, 0 if neither. Kept by value: a stage
     * the current draw does not use can outlive its surface.
     */
    uint8_t target_half_scale;
    uint8_t depth_pack;      /* MtlDepthPack */
    uint8_t sign_flip;       /* Signed: see signed_components() */
    bool aliased;            /* A depth buffer shares the address */
    uint8_t swizzle[4];
    MtlTexture *view;
    bool view_of_copy;
    /* Used when the target being drawn to is also sampled */
    MtlImage *copy;
    const MtlSurface *copy_of; /* What copy holds; only for comparing */
    uint64_t copy_seq;
    uint8_t copy_flip;
    unsigned int copy_width, copy_height;
    MtlImageFormat copy_format;
} MtlTextureSlot;

/* Counts since the last statistics line. */
typedef struct MtlStats {
    int64_t start_us;
    unsigned int presents, failed_presents, vram_presents, blank_presents;
    unsigned int skipped_presents; /* the screen already showed this image */
    unsigned int skin_repeats; /* same image, only the controls changed */
    int64_t present_us;
    int64_t acquire_us; /* Of present_us: waiting for a drawable */
    unsigned int flips;
    int64_t flip_wait_us;
    unsigned int draws, clears, skipped_clears, blits;
    unsigned int uploads, downloads;
    unsigned int evict_downloads, cpu_downloads, read_downloads;
    unsigned int incomplete_reads; /* By the CPU, with a draw left out */
    unsigned int queued_stores, store_waits, layout_changes;
    unsigned int rescaled_changes; /* Of those, to another resolution scale */
    unsigned int cpu_store_waits, texture_store_waits; /* Of those */
    unsigned int store_waits_avoided; /* Write backs under GPU copies */
    unsigned int swizzled_targets; /* Draws and clears into them */
    unsigned int texture_uploads, surface_textures, surface_copies;
    unsigned int composite_textures, composite_copies;
    unsigned int depth_packs;
    unsigned int depth_downloads; /* Depth buffers written back */
    unsigned int kept_depth_draws; /* Drew in the open pass with depth kept */
    unsigned int kept_color_draws; /* And with color kept */
    unsigned int gpu_waits; /* The PFIFO thread waited for the GPU */
    int64_t gpu_wait_us;
    unsigned int depth_waits; /* Depth write backs that waited */
    unsigned int depth_saves_queued; /* Without waiting, the GPU copies on */
    unsigned int depth_textures, unsupported_textures, missing_textures;
    uint64_t texture_upload_bytes;
    int64_t texture_us;
    int64_t upload_us, download_us;
    unsigned int shader_states, vertex_shaders, fragment_shaders;
    unsigned int failed_shaders;
    unsigned int direct_shaders, direct_failed; /* MSL without SPIR-V */
    int64_t shader_us;
    unsigned int cache_hits, cache_misses;
    int64_t translate_us, compile_us;
    unsigned int pipelines, failed_pipelines;
    int64_t pipeline_us;
    unsigned int async_shaders, async_pipelines, waiting_draws;
    /*
     * Disk cache hits and their pipelines sent to the compiler threads, and
     * how many of those were not done within the short wait for them.
     */
    unsigned int cached_jobs, cached_late;
    unsigned int waited_builds; /* For a draw that must not be left out */
    int64_t cached_wait_us;
    unsigned int drawn, no_target, no_shader, bad_vertices;
    unsigned int counted_draws, reports, report_clears, report_waits;
    unsigned int reports_immediate; /* written without a GPU wait */
    unsigned int reports_reused; /* answered with an earlier result */
    unsigned int video_presents;    /* presents with the PVIDEO overlay */
    unsigned int video_refused;     /* overlay on but not drawable */
    unsigned int offset_draws;
    unsigned int wrap_draws; /* Textures with cylindrical wrapping */
    uint64_t vertex_bytes;
    int64_t draw_us;
    uint64_t gpu_ns; /* Time the GPU was busy */
} MtlStats;

/* A GET_REPORT or CLEAR_REPORT_VALUE, resolved once its queries are done */
typedef struct MtlReport {
    bool clear;
    uint32_t parameter;
    uint32_t segment_end; /* Covers query segments before this one */
    uint64_t flip; /* guest_flips when the guest asked */
    bool answered; /* The guest got an earlier result (reuse_reports) */
} MtlReport;

/* The last result written for a report the guest asks for every frame */
typedef struct MtlPastReport {
    uint32_t parameter;
    uint32_t value;
    uint64_t flip; /* guest_flips when the guest asked for it */
    bool valid;
} MtlPastReport;
#define MTL_PAST_REPORTS 2 /* Games that ask for more are left alone */

typedef struct MtlQueryResult {
    uint32_t segment;
    uint64_t count;
} MtlQueryResult;

/* A few whole guest frames are logged operation by operation */
typedef struct MtlTrace {
    bool active;
    unsigned int frames, lines;
    int64_t next_us;
    unsigned int frame_draws; /* Counted whether or not tracing */
    char *last_line;
    unsigned int repeats;
    char pass[128];
    unsigned int pass_draws;
    /* A frame asked for by a screenshot: every draw, and its pixel shader */
    bool full;
    unsigned int full_frames;
    GHashTable *shaders; /* Those described so far, numbered from 1 */
} MtlTrace;

/*
 * Surfaces are guarded by pgraph.lock. Everything that touches the GPU runs on
 * the PFIFO thread.
 */
struct PGRAPHMtlState {
    MtlBackend *backend;
    QTAILQ_HEAD(, MtlSurface) surfaces;
    unsigned int num_surfaces;
    /*
     * Removed surfaces whose write back the GPU may not have finished. They
     * keep watching guest accesses until it has.
     */
    QTAILQ_HEAD(, MtlSurface) retired;
    bool retired_wanted;
    bool frame_ahead; /* CPU may run one frame ahead of the GPU */
    bool async_reports; /* Reports are written when the GPU gets to them */
    bool reuse_reports; /* Answer a waiting guest with the last result */
    bool late_present; /* take the drawable after the frame's GPU work */
    /* On-screen controls copied to the backend (sync_skin) */
    uint64_t skin_image_gen;
    MtlSkinQuad skin_quads[MTL_SKIN_MAX_QUADS];
    unsigned int skin_quad_count;
    bool skin_dirty;
    bool skin_repeat; /* Controls changed, frame did not: no new copy */
    bool rescale_layouts; /* Change layout and scale without a round trip */
    bool depth_writeback; /* Depth buffers are written back to video memory */
    hwaddr shadow_maps[8]; /* Depth buffers that were sampled as shadow maps */
    unsigned int next_shadow_map;

    bool downloads_pending; /* The guest CPU is waiting for one */
    QemuEvent downloads_complete;
    bool download_dirty_surfaces_pending;
    QemuEvent dirty_surfaces_download_complete;

    QTAILQ_HEAD(, MtlDepthSurface) depth_surfaces;
    unsigned int surface_generation; /* Changes when surfaces come or go */
    GHashTable *noted; /* Layout messages already logged */
    MtlTrace trace;
    uint64_t write_seq; /* Orders writes to color and depth targets */
    MtlDepthSurface *bound_depth; /* Of the targets last bound */

    GHashTable *textures;
    GHashTable *samplers;
    size_t texture_bytes;
    MtlTextureSlot texture_slots[NV2A_MAX_TEXTURES];

    /* For showing a framebuffer that no surface covers */
    MtlImage *vram_image;
    MtlImageFormat vram_image_format;
    unsigned int vram_image_width, vram_image_height;

    /* PVIDEO overlay frame (YUY2), reloaded from memory every present */
    MtlImage *video_image;
    unsigned int video_width, video_height;

    /* Every shader state seen, and the shaders built for them */
    GHashTable *programs;
    char *shader_cache_dir; /* NULL if not caching on disk */
    GHashTable *vertex_shaders;
    GHashTable *fragment_shaders;
    MtlProgram *program; /* Current, owned by the table */
    unsigned int total_failed_shaders, total_failed_pipelines;
    unsigned int total_direct_failed;
    bool direct_msl; /* Write pixel shaders as MSL directly */
    unsigned int logged_shader_failures;

    GHashTable *pipelines; /* MtlPipelineDesc -> MtlPipelineSlot */
    MtlCompiler *compiler; /* NULL: everything is built on this thread */
    /* Virtual time before which draws wait for builds instead of skipping */
    int64_t boot_builds_until_ns;
    bool build_now; /* The current draw must not be left out */
    /*
     * How long a disk cache hit (or its pipeline) is waited for on this
     * thread before its draws are skipped; 0: built here (the old way)
     */
    int64_t cached_wait_us;
    GHashTable *depth_states;
    PrimRewriteBuf rewrite_buf;
    /* Depth buffer of the last draw that used one (keep_pass_depth) */
    MtlDepthSurface *pass_depth;
    bool keep_pass_depth;
    /* Color target of the last draw that had one (keep_pass_color) */
    MtlSurface *pass_color;
    bool keep_pass_color;

    uint64_t guest_flips;
    MtlStats stats;
    unsigned int draws_since_timed; /* See DRAW_TIME_EVERY */
    MtlStats hud_base; /* stats at the last stats overlay update */
    int64_t hud_start_us;
    /* From the UI thread: present requests, and those already pending */
    unsigned int present_requests, present_coalesced;

    /*
     * Occlusion queries. Draws that count samples are grouped into segments;
     * a report adds up the segments before it.
     */
    bool queries; /* Off: every report reads 0 (XEMU_IOS_METAL_QUERIES=0) */
    uint32_t query_segment; /* Of the draws being counted; 0 if not counting */
    uint32_t next_query_segment;
    unsigned int half_scale; /* The resolution scale, in half steps */
    bool new_query_needed;
    GArray *reports;       /* MtlReport, in order */
    MtlPastReport past_reports[MTL_PAST_REPORTS];
    unsigned int next_past_report;
    unsigned int frame_reports, last_frame_reports; /* GET_REPORTs */
    GArray *query_results; /* MtlQueryResult, read back, in segment order */
    uint64_t zpass_count;  /* Of the results already added up */
    uint32_t *query_segments_buf;
    uint64_t *query_counts_buf;

    /* What the last present showed, to skip presenting the same image again */
    struct {
        bool valid;
        bool late; /* Through mtl_backend_present_late */
        const MtlSurface *surface;
        uint64_t write_seq;
        hwaddr addr;
        unsigned int width, height;
        float aspect;
        double region[4]; /* xemu_ios_display_region fractions, or 0s */
        double drawable_width, drawable_height;
        int64_t time_us;
    } last_present;
    bool flip_request;       /* The guest shows another buffer (atomic) */
    int64_t flip_present_us; /* Last present that followed one */
};

/* surface.c */
/* Waits for the GPU, including every queued write to video memory */
void pgraph_mtl_wait(NV2AState *d);
/* The wait at a guest flip */
void pgraph_mtl_end_frame(NV2AState *d);
void pgraph_mtl_note_shadow_map(PGRAPHMtlState *r, hwaddr addr);
void pgraph_mtl_init_surfaces(PGRAPHState *pg);
void pgraph_mtl_finalize_surfaces(PGRAPHState *pg);
void pgraph_mtl_clear_surface(NV2AState *d, uint32_t parameter);
MtlSurface *pgraph_mtl_surface_get(NV2AState *d, hwaddr addr);
MtlSurface *pgraph_mtl_surface_get_within(NV2AState *d, hwaddr addr);
void pgraph_mtl_surface_upload_if_pending(NV2AState *d, MtlSurface *surface);
void pgraph_mtl_surface_download_if_dirty(NV2AState *d, MtlSurface *surface);
/* The w_scale of mtl_image_pack_depth() for a depth buffer */
float pgraph_mtl_w_scale(const MtlDepthSurface *depth);
/* Write a depth buffer back to video memory and wait, if it was drawn */
void pgraph_mtl_depth_download_if_dirty(NV2AState *d, MtlDepthSurface *depth);
void pgraph_mtl_process_pending_downloads(NV2AState *d);
void pgraph_mtl_download_dirty_surfaces(NV2AState *d);
void pgraph_mtl_expire_surfaces(NV2AState *d);
void pgraph_mtl_surface_flush(NV2AState *d);
bool pgraph_mtl_bind_targets(NV2AState *d, bool want_color, bool want_zeta,
                             MtlSurface **color, MtlImage **depth,
                             unsigned int *width, unsigned int *height);
/*
 * Before a draw with a depth test: make the bound depth buffer store w if it
 * should. Returns whether it does.
 */
bool pgraph_mtl_prepare_depth(NV2AState *d, bool z_perspective);
void pgraph_mtl_mark_drawn(NV2AState *d, MtlSurface *color, bool color_write,
                           bool depth_write);
void pgraph_mtl_download_surfaces_in_range(NV2AState *d, hwaddr start,
                                           hwaddr len);
/* The same, but leaves the given surfaces alone (their pixels go elsewhere) */
void pgraph_mtl_download_surfaces_in_range_except(NV2AState *d, hwaddr start,
                                                  hwaddr len,
                                                  MtlSurface *const *keep,
                                                  unsigned int num_keep);

/* shaders.c */
void pgraph_mtl_init_shaders(PGRAPHState *pg);
void pgraph_mtl_finalize_shaders(PGRAPHState *pg);
MtlProgram *pgraph_mtl_get_program(PGRAPHState *pg);
void pgraph_mtl_write_uniforms(PGRAPHState *pg, const MtlProgram *program,
                               unsigned int target_half_scale,
                               uint8_t *vertex, uint8_t *fragment);
void pgraph_mtl_log_shader_failure(PGRAPHMtlState *r, const char *what,
                                   const char *error, const char *glsl,
                                   const char *msl);
/* Whether both shaders of a program have been built (or failed) */
bool pgraph_mtl_program_ready(const MtlProgram *program);
/* Wait until a compiler thread has built a shader or pipeline (its ready) */
void pgraph_mtl_wait_for_build(PGRAPHMtlState *r, const int *ready);
/*
 * Build a pipeline into a new slot, on the compiler thread if async and there
 * is one, otherwise now.
 */
void pgraph_mtl_build_pipeline(PGRAPHMtlState *r, MtlPipelineSlot *slot,
                               const MtlPipelineDesc *desc, bool async);
/* Account for work the compiler thread finished; PFIFO thread only */
void pgraph_mtl_collect_compiled(PGRAPHMtlState *r);
/* Finish all queued work and end the compiler thread */
void pgraph_mtl_stop_compiler(PGRAPHState *pg);

/* Logs a message the first time it occurs, to describe how a game uses memory */
void pgraph_mtl_note(PGRAPHMtlState *r, const char *format, ...)
    G_GNUC_PRINTF(2, 3);

/* trace.c */
void pgraph_mtl_trace(PGRAPHMtlState *r, const char *format, ...)
    G_GNUC_PRINTF(2, 3);
void pgraph_mtl_trace_flip(NV2AState *d);
/* Called by the app, on any thread: log the next whole frame in detail */
void xemu_ios_trace_frame(void);
void pgraph_mtl_trace_draw(NV2AState *d, const MtlProgram *program,
                           const MtlSurface *color, bool depth,
                           const MtlDraw *draw, unsigned int vertices);
void pgraph_mtl_trace_finalize(PGRAPHMtlState *r);

/* texture.c */
void pgraph_mtl_init_textures(PGRAPHState *pg);
void pgraph_mtl_finalize_textures(PGRAPHState *pg);
void pgraph_mtl_expire_textures(NV2AState *d);
/* Fill in pg->offset_tex. Before pgraph_mtl_get_program(). */
void pgraph_mtl_find_signed_textures(PGRAPHState *pg);
/* Fill in pg->blend_border. After pgraph_mtl_find_signed_textures(). */
void pgraph_mtl_find_border_colors(PGRAPHState *pg);
void pgraph_mtl_bind_textures(NV2AState *d, const MtlProgram *program,
                              const MtlSurface *target, MtlDraw *draw);

/* renderer.c */
/* Before a draw that counts samples: may wait for the GPU */
void pgraph_mtl_query_reserve(NV2AState *d);

/* draw.c */
void pgraph_mtl_init_draw(PGRAPHState *pg);
void pgraph_mtl_finalize_draw(PGRAPHState *pg);
void pgraph_mtl_flush_draw(NV2AState *d);

/* blit.c */
void pgraph_mtl_image_blit(NV2AState *d);

#endif
