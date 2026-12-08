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
#include "backend.h"

/* A color render target in guest video memory and its GPU copy. */
typedef struct MtlSurface {
    QTAILQ_ENTRY(MtlSurface) entry;

    hwaddr vram_addr;
    size_t size;
    unsigned int width, height, pitch, bytes_per_pixel;
    MtlImageFormat format;

    bool draw_dirty;       /* The GPU copy is newer than video memory */
    bool upload_pending;   /* Video memory is newer than the GPU copy */
    bool download_pending; /* The CPU is waiting for video memory */
    int frame_time;

    MtlImage *image;
    MemAccessCallback *access_cb;
} MtlSurface;

/* Counts since the last statistics line. */
typedef struct MtlStats {
    int64_t start_us;
    unsigned int presents, failed_presents, vram_presents, blank_presents;
    int64_t present_us;
    unsigned int flips;
    int64_t flip_wait_us;
    unsigned int draws, clears, skipped_clears, blits;
    unsigned int uploads, downloads;
    int64_t upload_us, download_us;
    unsigned int shader_states, vertex_shaders, fragment_shaders;
    unsigned int failed_shaders, failed_links, geometry_states;
    int64_t shader_us;
} MtlStats;

/*
 * Surfaces are guarded by pgraph.lock. Everything that touches the GPU runs on
 * the PFIFO thread.
 */
struct PGRAPHMtlState {
    MtlBackend *backend;
    QTAILQ_HEAD(, MtlSurface) surfaces;
    unsigned int num_surfaces;

    bool downloads_pending;
    QemuEvent downloads_complete;
    bool download_dirty_surfaces_pending;
    QemuEvent dirty_surfaces_download_complete;

    /* For showing a framebuffer that no surface covers */
    MtlImage *vram_image;
    MtlImageFormat vram_image_format;
    unsigned int vram_image_width, vram_image_height;

    /* Every shader state seen, and the shaders built for them */
    GHashTable *shader_states;
    GHashTable *vertex_shaders;
    GHashTable *fragment_shaders;
    const struct ShaderState *shader_state; /* Current, owned by the table */
    unsigned int total_failed_shaders, total_failed_links;
    unsigned int logged_shader_failures;

    uint64_t guest_flips;
    MtlStats stats;
};

/* surface.c */
void pgraph_mtl_init_surfaces(PGRAPHState *pg);
void pgraph_mtl_finalize_surfaces(PGRAPHState *pg);
void pgraph_mtl_clear_surface(NV2AState *d, uint32_t parameter);
MtlSurface *pgraph_mtl_surface_get(NV2AState *d, hwaddr addr);
MtlSurface *pgraph_mtl_surface_get_within(NV2AState *d, hwaddr addr);
void pgraph_mtl_surface_upload_if_pending(NV2AState *d, MtlSurface *surface);
void pgraph_mtl_surface_download_if_dirty(NV2AState *d, MtlSurface *surface);
void pgraph_mtl_process_pending_downloads(NV2AState *d);
void pgraph_mtl_download_dirty_surfaces(NV2AState *d);
void pgraph_mtl_expire_surfaces(NV2AState *d);
void pgraph_mtl_surface_flush(NV2AState *d);

/* shaders.c */
void pgraph_mtl_init_shaders(PGRAPHState *pg);
void pgraph_mtl_finalize_shaders(PGRAPHState *pg);
void pgraph_mtl_prepare_draw_shaders(NV2AState *d);

/* blit.c */
void pgraph_mtl_image_blit(NV2AState *d);

#endif
