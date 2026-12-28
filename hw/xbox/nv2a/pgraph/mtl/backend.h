/*
 * Geforce NV2A PGRAPH Metal Renderer: Metal backend
 *
 * Plain C interface, so the Objective-C side needs no QEMU headers.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_BACKEND_H
#define HW_XBOX_NV2A_PGRAPH_MTL_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MtlBackend MtlBackend;
typedef struct MtlImage MtlImage;
typedef struct MtlShader MtlShader;
typedef struct MtlPipeline MtlPipeline;
typedef struct MtlDepthState MtlDepthState;
typedef struct MtlTexture MtlTexture;
typedef struct MtlSampler MtlSampler;

typedef enum MtlImageFormat {
    MTL_IMAGE_BGRA8,
    MTL_IMAGE_B5G6R5,
    MTL_IMAGE_BGR5A1,
    MTL_IMAGE_FORMAT_COUNT,
    MTL_IMAGE_DEPTH_STENCIL = MTL_IMAGE_FORMAT_COUNT, /* Never loaded/stored */
    /* Depth buffers packed for sampling; never loaded/stored or cleared */
    MTL_IMAGE_R32_UINT,
    MTL_IMAGE_R16,
    /* Packed 4:2:2 video (Y0 U Y1 V bytes); sample only, even width */
    MTL_IMAGE_YUY2,
} MtlImageFormat;

/* Channel bits for mtl_image_clear */
#define MTL_CHANNEL_R 1
#define MTL_CHANNEL_G 2
#define MTL_CHANNEL_B 4
#define MTL_CHANNEL_A 8
#define MTL_CHANNEL_ALL 15

/*
 * Guest video memory is wrapped, not copied: the GPU reads and writes it in
 * place. It must be page aligned. Returns NULL and sets *error to a static
 * message on failure.
 */
MtlBackend *mtl_backend_create(void *metal_layer, void *vram, size_t vram_size,
                               const char **error);
void mtl_backend_destroy(MtlBackend *backend);

/*
 * Resolution scaling: the factor for images made by mtl_target_create. Set
 * once, before any is made.
 */
void mtl_backend_set_scale(MtlBackend *backend, unsigned int half_scale);

/* An image at the guest's size */
MtlImage *mtl_image_create(MtlBackend *backend, MtlImageFormat format,
                           unsigned int width, unsigned int height);
/*
 * A render target (or a copy of one) holding scale x scale pixels for each
 * guest pixel. Everywhere below, sizes, rectangles and memory layouts stay in
 * guest pixels: loads scale up and stores scale down (nearest).
 */
MtlImage *mtl_target_create(MtlBackend *backend, MtlImageFormat format,
                            unsigned int width, unsigned int height);
/* The same, at a given scale in half steps */
MtlImage *mtl_target_create_scaled(MtlBackend *backend, MtlImageFormat format,
                                   unsigned int width, unsigned int height,
                                   unsigned int half_scale);
void mtl_image_destroy(MtlImage *image);
MtlImageFormat mtl_image_format(const MtlImage *image);
/* The scale an image was made with, in half steps: 2 is guest size */
unsigned int mtl_image_half_scale(const MtlImage *image);

/*
 * The Xbox draws a screen-filling quad from the center of the first pixel on.
 * Above 1x a pixel is split up, and the parts before that center are left out:
 * at the left and the top a line stays uncovered. A game's glow, fade or black
 * bars miss it, and what is under them shows. Some quads start half a pixel
 * later (Fable's loading screens) and miss all of the first pixel, on an Xbox
 * too, where the edge of the TV hid it. So the frame is shown without its first
 * pixel, which is this many of the frame's pixels.
 */
static inline unsigned int mtl_uncovered_edge(unsigned int half_scale)
{
    return half_scale / 2;
}

/*
 * Copy between video memory and an image. Both are queued, in order with all
 * other work. The caller must mtl_backend_wait() before the CPU reads what a
 * store writes, or writes what either one touches.
 */
void mtl_image_load(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                    size_t pitch);
void mtl_image_store(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                     size_t pitch);

/*
 * The same with video memory in the guest's swizzled layout, rearranged by the
 * GPU. The image's guest size must be powers of two, and its pixels bpp bytes.
 */
void mtl_image_load_swizzled(MtlBackend *backend, MtlImage *image,
                             size_t vram_offset, unsigned int bpp);
void mtl_image_store_swizzled(MtlBackend *backend, MtlImage *image,
                              size_t vram_offset, unsigned int bpp);

/* Queued; the rectangle must lie within the image. */
void mtl_image_clear(MtlBackend *backend, MtlImage *image, unsigned int x,
                     unsigned int y, unsigned int width, unsigned int height,
                     const float rgba[4], unsigned int channels);

/* Block until all queued work has finished. */
void mtl_backend_wait(MtlBackend *backend);

/*
 * Let the CPU run one frame ahead of the GPU: presenting stops waiting, and
 * the caller ends each guest frame with mtl_backend_end_frame().
 */
bool mtl_backend_enable_frame_ahead(MtlBackend *backend);

/*
 * Only with frame ahead. Submit the frame just built and block until the one
 * before it has finished.
 */
void mtl_backend_end_frame(MtlBackend *backend);

/*
 * Compile MSL with entry point "main0". Returns NULL and fills in error on
 * failure.
 */
MtlShader *mtl_shader_create(MtlBackend *backend, const char *msl, char *error,
                             size_t error_size);
void mtl_shader_destroy(MtlShader *shader);

/* Which parts of a depth/stencil image to clear; queued */
void mtl_image_clear_depth(MtlBackend *backend, MtlImage *image,
                           unsigned int x, unsigned int y, unsigned int width,
                           unsigned int height, bool clear_depth, float depth,
                           bool clear_stencil, unsigned int stencil);

typedef enum MtlTexFormat {
    MTL_TEX_BGRA8,
    MTL_TEX_RGBA8,
    MTL_TEX_RGBA8_SNORM,
    MTL_TEX_B5G6R5,
    MTL_TEX_BGR5A1,
    MTL_TEX_R8,
    MTL_TEX_RG8,
    MTL_TEX_R16,
    MTL_TEX_RG16,
    MTL_TEX_R32_UINT,
    MTL_TEX_BC1,
    MTL_TEX_BC2,
    MTL_TEX_BC3,
} MtlTexFormat;

typedef enum MtlTextureKind {
    MTL_TEXTURE_2D,
    MTL_TEXTURE_3D,
    MTL_TEXTURE_CUBE,
} MtlTextureKind;

typedef enum MtlSwizzle {
    MTL_SWIZZLE_IDENTITY,
    MTL_SWIZZLE_ZERO,
    MTL_SWIZZLE_ONE,
    MTL_SWIZZLE_R,
    MTL_SWIZZLE_G,
    MTL_SWIZZLE_B,
    MTL_SWIZZLE_A,
} MtlSwizzle;

typedef struct MtlTextureDesc {
    unsigned int type; /* MtlTextureKind */
    MtlTexFormat format;
    unsigned int width, height, depth, levels;
    uint8_t swizzle[4];
} MtlTextureDesc;

bool mtl_backend_supports_bc(MtlBackend *backend);
MtlTexture *mtl_texture_create(MtlBackend *backend, const MtlTextureDesc *desc);
/* Only before the texture is first drawn with */
void mtl_texture_write(MtlTexture *texture, unsigned int level,
                       unsigned int face, const void *data, unsigned int width,
                       unsigned int height, unsigned int depth,
                       size_t bytes_per_row, size_t bytes_per_image);
/* Another view of a render target's pixels */
MtlTexture *mtl_texture_from_image(MtlBackend *backend, MtlImage *image,
                                   const uint8_t swizzle[4]);
void mtl_texture_destroy(MtlTexture *texture);
/*
 * Copy a render target's pixels into one mip level of a texture, on the GPU.
 * False if the formats or sizes do not allow it. flip has a bit for each
 * component (bits 0-3: RGBA) of a BGRA8 image that is two's complement and is
 * to be stored as value + 128.
 */
bool mtl_texture_copy_from_image(MtlBackend *backend, MtlTexture *dst,
                                 unsigned int level, MtlImage *src,
                                 unsigned int flip);
/*
 * Queued. Writes the top left of a depth/stencil image (dst may be smaller)
 * as the guest would read it: into BGRA8 as the bytes of Z24S8 words, into
 * R32_UINT as the Z24S8 words themselves (depth << 8 | stencil), and into R16
 * as Z16 words. float_depth picks the NV2A float depth encodings (24-bit and
 * 16-bit) over fixed point. w_scale is 0, or for a depth buffer that holds w
 * pgraph_glsl_w_depth_scale().
 */
void mtl_image_pack_depth(MtlBackend *backend, MtlImage *dst, MtlImage *depth,
                          bool float_depth, float w_scale);

/* Queued; both images have the same size and format. flip as above. */
void mtl_image_copy(MtlBackend *backend, MtlImage *dst, MtlImage *src,
                    unsigned int flip);

/* Compared and hashed as bytes: zero it before filling it in. */
typedef struct MtlSamplerDesc {
    uint8_t min_linear, mag_linear;
    uint8_t mip; /* 0 none, 1 nearest, 2 linear */
    uint8_t address_u, address_v, address_w; /* Register encodings */
    uint8_t lod_min, lod_max, anisotropy;
    uint8_t border; /* 0 transparent, 1 black, 2 white */
} MtlSamplerDesc;

MtlSampler *mtl_sampler_create(MtlBackend *backend,
                               const MtlSamplerDesc *desc);
void mtl_sampler_destroy(MtlSampler *sampler);

#define MTL_NUM_ATTRIBUTES 16
/* The last four hold a stage's second sampler: see PshState.blend_border */
#define MTL_NUM_TEXTURE_SLOTS 8
#define MTL_VERTEX_UNIFORM_INDEX 16
#define MTL_FRAGMENT_UNIFORM_INDEX 0
#define MTL_FIRST_TEXTURE_INDEX 1
#define MTL_NO_COLOR (-1)

typedef enum MtlVertexKind {
    MTL_VERTEX_NONE,
    MTL_VERTEX_UBYTE_NORM,
    MTL_VERTEX_SHORT_NORM,
    MTL_VERTEX_SHORT,
    MTL_VERTEX_FLOAT,
    MTL_VERTEX_INT,
} MtlVertexKind;

/* Compared and hashed as bytes: zero it before filling it in. */
typedef struct MtlPipelineDesc {
    MtlShader *vertex;
    MtlShader *fragment;
    int32_t color_format; /* MtlImageFormat or MTL_NO_COLOR */
    uint8_t has_depth;
    uint8_t color_write; /* MTL_CHANNEL_* */
    uint8_t blend;
    /* Hardware encodings, as in the PGRAPH registers */
    uint8_t blend_sfactor, blend_dfactor, blend_equation;
    struct {
        uint8_t kind; /* MtlVertexKind */
        uint8_t count;
        uint16_t stride; /* A multiple of 4 */
    } attributes[MTL_NUM_ATTRIBUTES];
} MtlPipelineDesc;

/* Compared and hashed as bytes: zero it before filling it in. */
typedef struct MtlDepthDesc {
    uint8_t depth_test, depth_write, depth_func;
    uint8_t stencil_test, stencil_func, read_mask, write_mask;
    uint8_t op_fail, op_zfail, op_zpass;
} MtlDepthDesc;

MtlPipeline *mtl_pipeline_create(MtlBackend *backend,
                                 const MtlPipelineDesc *desc, char *error,
                                 size_t error_size);
void mtl_pipeline_destroy(MtlPipeline *pipeline);
MtlDepthState *mtl_depth_state_create(MtlBackend *backend,
                                      const MtlDepthDesc *desc);
void mtl_depth_state_destroy(MtlDepthState *state);

/*
 * Per-draw data lives in a ring that is reused once the GPU is done with it.
 * Reserve room for everything a draw needs first (this may wait for the GPU),
 * then allocate. Nothing that waits may run between the two.
 */
bool mtl_ring_reserve(MtlBackend *backend, size_t size, unsigned int pieces);
void *mtl_ring_alloc(MtlBackend *backend, size_t size, size_t *offset);

typedef enum MtlPrimitive {
    MTL_PRIM_POINTS,
    MTL_PRIM_LINES,
    MTL_PRIM_TRIANGLES,
} MtlPrimitive;

typedef struct MtlDraw {
    MtlImage *color; /* Either may be NULL, but not both */
    MtlImage *depth;
    MtlPipeline *pipeline;
    MtlDepthState *depth_state;
    unsigned int viewport_width, viewport_height;
    unsigned int scissor_x, scissor_y, scissor_width, scissor_height;
    unsigned int cull; /* 0 none, 1 front, 2 back */
    bool front_ccw;
    bool wireframe;
    float blend_color[4];
    unsigned int stencil_ref;
    float depth_slope; /* Polygon offset slope factor (depth bias) */

    /* Ring offsets */
    uint16_t attributes; /* Which vertex buffers are set */
    size_t attribute_offsets[MTL_NUM_ATTRIBUTES];
    bool has_vertex_uniforms, has_fragment_uniforms;
    size_t vertex_uniforms, fragment_uniforms;
    uint8_t samplers[MTL_NUM_TEXTURE_SLOTS]; /* MtlSamplerKind */
    /* A used slot with no texture gets a stand-in */
    MtlTexture *textures[MTL_NUM_TEXTURE_SLOTS];
    MtlSampler *texture_samplers[MTL_NUM_TEXTURE_SLOTS];

    /*
     * Nonzero: add the samples that pass the depth and stencil tests to this
     * occlusion query segment (see mtl_query_*)
     */
    uint32_t query;

    MtlPrimitive primitive;
    unsigned int index_count; /* Zero to draw consecutive vertices */
    size_t index_offset;      /* 32-bit indices */
    unsigned int vertex_start, vertex_count;
} MtlDraw;

/* Queued. Draws to the same targets share a render pass. */
void mtl_draw(MtlBackend *backend, const MtlDraw *draw);

/*
 * Occlusion queries. A draw with a nonzero query segment counts its passing
 * samples into a slot of a GPU buffer; each segment uses a slot per render
 * pass. mtl_query_free() is how many slots are left: with none, the caller
 * must mtl_backend_wait() and mtl_query_read() before the next counting draw.
 * mtl_query_read() returns the slots the GPU is known to have finished, in the
 * order they were taken (so segments never decrease), and frees them. After
 * mtl_backend_wait() that is all of them.
 */
#define MTL_MAX_QUERIES 4096
unsigned int mtl_query_free(MtlBackend *backend);
unsigned int mtl_query_read(MtlBackend *backend, uint32_t *segments,
                            uint64_t *counts);
/*
 * The segment of the oldest slot not yet read, the oldest the GPU has not
 * finished, or the oldest not yet handed to the GPU. UINT32_MAX if none.
 */
uint32_t mtl_query_unread_segment(MtlBackend *backend);
uint32_t mtl_query_unfinished_segment(MtlBackend *backend);
uint32_t mtl_query_unsubmitted_segment(MtlBackend *backend);
/* Call done(opaque), from another thread, when the GPU finishes slots */
void mtl_backend_set_query_callback(MtlBackend *backend,
                                    void (*done)(void *opaque), void *opaque);

/* Hand queued work to the GPU without waiting for it. */
void mtl_backend_flush(MtlBackend *backend);

/*
 * GPU time of the work that finished since the last call, in nanoseconds
 * (sum of each command buffer's GPU start to end).
 */
uint64_t mtl_backend_take_gpu_ns(MtlBackend *backend);

/*
 * Presents that reached the screen since the last call (from the drawables'
 * presented handlers), those iOS dropped, and the gaps between shown ones:
 * <12, 12-20, 20-28, 28-36, 36-60 and 60+ ms (one 60 Hz refresh is 16.7 ms).
 */
typedef struct MtlShownStats {
    unsigned int shown, dropped;
    unsigned int gaps[6];
    double max_gap_ms;
} MtlShownStats;
void mtl_backend_take_shown_stats(MtlBackend *backend, MtlShownStats *out);

/*
 * Draws are submitted to the GPU in batches of @draws. With @defer the
 * submit waits for the open render pass to end (up to 8 batches), since
 * ending a pass early stores and reloads its whole targets.
 */
void mtl_backend_set_submit(MtlBackend *backend, unsigned int draws,
                            bool defer);
/*
 * Whole depth/stencil clears become the next draw pass's load action instead
 * of a pass of their own.
 */
void mtl_backend_set_fold_clears(MtlBackend *backend, bool fold);
/*
 * Present without holding a drawable during the frame's GPU work: the frame
 * is copied on the GPU, and when that is done a drawable is taken and drawn
 * on another thread. Newer frames replace ones not shown yet. No video
 * overlay (use mtl_backend_present_drawable for that). wait_for_gpu as for
 * mtl_backend_present_drawable.
 */
bool mtl_backend_present_late(MtlBackend *backend, MtlImage *image,
                              float aspect, const double *region,
                              bool *wait_for_gpu);
/*
 * Present the frame of the last mtl_backend_present_late again, with the
 * on-screen controls as they are now: no copy, and the open render pass goes
 * on. False if there is no such frame; then present it the usual way.
 */
bool mtl_backend_present_late_again(MtlBackend *backend);
void mtl_backend_take_late_stats(MtlBackend *backend, unsigned int *presented,
                                 unsigned int *skipped);

/*
 * On-screen controls drawn over the frame by every present, in order.
 * Rectangles are fractions of the drawable from the top left; texture is
 * an index given to mtl_backend_skin_upload (premultiplied BGRA pixels).
 */
#define MTL_SKIN_MAX_QUADS 64
typedef struct MtlSkinQuad {
    float x, y, w, h;
    float alpha;
    unsigned int texture;
} MtlSkinQuad;
void mtl_backend_skin_upload(MtlBackend *backend, unsigned int index,
                             const void *pixels, unsigned int width,
                             unsigned int height, unsigned int stride);
void mtl_backend_set_skin_quads(MtlBackend *backend, const MtlSkinQuad *quads,
                                unsigned int count);

/* Smooth the frame's edges as it is presented (not under a video overlay) */
void mtl_backend_set_fxaa(MtlBackend *backend, bool fxaa);
/* Command buffers submitted since the last call */
unsigned int mtl_backend_take_submits(MtlBackend *backend);
/* Whether a draw pass into exactly these targets is open */
bool mtl_backend_pass_targets(MtlBackend *backend, const MtlImage *color,
                              const MtlImage *depth);
/*
 * With the profiler on: print GPU time per render pass kind and for the most
 * expensive pass shapes since the last call, then reset.
 */
void mtl_backend_gpu_profile_report(MtlBackend *backend, double seconds);

/* Show an image (or black, if NULL) at the given aspect ratio. */
bool mtl_backend_present(MtlBackend *backend, MtlImage *image, float aspect);

/*
 * The same in two steps, so the caller can drop locks while waiting.
 * acquire_drawable blocks until the display has a free drawable (NULL if
 * none). present_drawable draws into it, presents and commits, and consumes
 * the drawable; *wait_for_gpu tells whether the caller must then call
 * mtl_backend_wait() (true unless frame ahead is on).
 */
void *mtl_backend_acquire_drawable(MtlBackend *backend);

/*
 * Present into a different CAMetalLayer from now on (the app made a new one,
 * for example after switching games). Returns true if the layer changed.
 */
bool mtl_backend_set_layer(MtlBackend *backend, void *metal_layer);

/* The layer's current drawable size in pixels (0 x 0 without a layer). */
void mtl_backend_layer_drawable_size(MtlBackend *backend, double *width,
                                     double *height);
/*
 * The PVIDEO video overlay, drawn over the frame as it is presented. All
 * positions are in pixels of the displayed frame (its top left is 0,0).
 */
typedef struct MtlOverlay {
    MtlImage *video;       /* MTL_IMAGE_YUY2 */
    float in_pos[2];       /* first source pixel (POINT_IN) */
    float out_pos[2];      /* where it goes (POINT_OUT) */
    float out_size[2];     /* SIZE_OUT */
    float scale[2];        /* source pixels per output pixel */
    bool color_key;        /* only where the frame has this color */
    float key[3];          /* 0-255 */
    float key_levels[3];   /* the frame's levels per channel, e.g. 31,63,31 */
} MtlOverlay;

/*
 * region: x, y, width, height of the area to show the image in, as fractions
 * of the drawable (from the top left), or NULL for the whole drawable.
 */
bool mtl_backend_present_drawable(MtlBackend *backend, void *drawable,
                                  MtlImage *image, float aspect,
                                  const double *region,
                                  const MtlOverlay *overlay,
                                  bool *wait_for_gpu);

#endif
