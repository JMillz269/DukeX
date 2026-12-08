/*
 * Geforce NV2A PGRAPH Metal Renderer: color surfaces
 *
 * Follows the surface rules of the Vulkan renderer. Depth/stencil surfaces,
 * swizzled surfaces and resolution scaling are not handled yet.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "system/tcg.h"

#define MAX_SURFACE_FRAME_AGE 5
#define MAX_SURFACE_DIMENSION 8192

static bool overlaps(const MtlSurface *surface, hwaddr start, hwaddr len)
{
    return !(surface->vram_addr >= start + len ||
             start >= surface->vram_addr + surface->size);
}

MtlSurface *pgraph_mtl_surface_get(NV2AState *d, hwaddr addr)
{
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &d->pgraph.mtl_renderer_state->surfaces, entry) {
        if (surface->vram_addr == addr) {
            return surface;
        }
    }
    return NULL;
}

MtlSurface *pgraph_mtl_surface_get_within(NV2AState *d, hwaddr addr)
{
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &d->pgraph.mtl_renderer_state->surfaces, entry) {
        if (addr >= surface->vram_addr &&
            addr < surface->vram_addr + surface->size) {
            return surface;
        }
    }
    return NULL;
}

void pgraph_mtl_surface_upload_if_pending(NV2AState *d, MtlSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!surface->upload_pending) {
        return;
    }

    int64_t start = g_get_monotonic_time();
    mtl_image_load(r->backend, surface->image, surface->vram_addr,
                   surface->pitch);
    r->stats.upload_us += g_get_monotonic_time() - start;
    r->stats.uploads++;
    surface->upload_pending = false;
}

static void download_surface(NV2AState *d, MtlSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    int64_t start = g_get_monotonic_time();

    mtl_image_store(r->backend, surface->image, surface->vram_addr,
                    surface->pitch);

    memory_region_set_client_dirty(d->vram, surface->vram_addr,
                                   surface->pitch * surface->height,
                                   DIRTY_MEMORY_VGA);
    memory_region_set_client_dirty(d->vram, surface->vram_addr,
                                   surface->pitch * surface->height,
                                   DIRTY_MEMORY_NV2A_TEX);

    r->stats.download_us += g_get_monotonic_time() - start;
    r->stats.downloads++;
    surface->download_pending = false;
    surface->draw_dirty = false;
}

void pgraph_mtl_surface_download_if_dirty(NV2AState *d, MtlSurface *surface)
{
    if (surface->draw_dirty) {
        download_surface(d, surface);
    }
}

void pgraph_mtl_process_pending_downloads(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (surface->download_pending) {
            download_surface(d, surface);
        }
    }

    qatomic_set(&r->downloads_pending, false);
    qemu_event_set(&r->downloads_complete);
}

void pgraph_mtl_download_dirty_surfaces(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        pgraph_mtl_surface_download_if_dirty(d, surface);
    }

    qatomic_set(&r->download_dirty_surfaces_pending, false);
    qemu_event_set(&r->dirty_surfaces_download_complete);
}

/* Runs on the CPU thread when the guest touches a surface's memory. */
static void surface_access_callback(void *opaque, MemoryRegion *mr,
                                    hwaddr addr, hwaddr len, bool write)
{
    NV2AState *d = opaque;
    bool wait_for_download = false;

    qemu_mutex_lock(&d->pgraph.lock);

    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;
    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (!overlaps(surface, addr, len)) {
            continue;
        }
        if (surface->draw_dirty) {
            surface->download_pending = true;
            wait_for_download = true;
        }
        if (write) {
            surface->upload_pending = true;
        }
    }

    qemu_mutex_unlock(&d->pgraph.lock);

    if (wait_for_download) {
        qemu_mutex_lock(&d->pfifo.lock);
        qemu_event_reset(&r->downloads_complete);
        qatomic_set(&r->downloads_pending, true);
        pfifo_kick(d);
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_event_wait(&r->downloads_complete);
    }
}

static void remove_surface(NV2AState *d, MtlSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (tcg_enabled()) {
        mem_access_callback_remove_by_ref(qemu_get_cpu(0), surface->access_cb);
    }
    QTAILQ_REMOVE(&r->surfaces, surface, entry);
    r->num_surfaces--;
    mtl_image_destroy(surface->image);
    g_free(surface);
}

static void evict_surface(NV2AState *d, MtlSurface *surface)
{
    pgraph_mtl_surface_download_if_dirty(d, surface);
    remove_surface(d, surface);
}

void pgraph_mtl_expire_surfaces(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface, *next;

    QTAILQ_FOREACH_SAFE(surface, &r->surfaces, entry, next) {
        if ((int)(d->pgraph.frame_time - surface->frame_time) >=
            MAX_SURFACE_FRAME_AGE) {
            evict_surface(d, surface);
        }
    }
}

static bool color_format_info(unsigned int color_format,
                              MtlImageFormat *format, unsigned int *bpp)
{
    switch (color_format) {
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_Z1R5G5B5:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_O1R5G5B5:
        *format = MTL_IMAGE_BGR5A1;
        *bpp = 2;
        return true;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5:
        *format = MTL_IMAGE_B5G6R5;
        *bpp = 2;
        return true;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_O8R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8:
        *format = MTL_IMAGE_BGRA8;
        *bpp = 4;
        return true;
    default:
        return false;
    }
}

/* Find or create the surface for the current color render target. */
static MtlSurface *color_surface(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    MtlImageFormat format;
    unsigned int bpp;

    if (pg->surface_type == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE ||
        !color_format_info(pg->surface_shape.color_format, &format, &bpp)) {
        return NULL;
    }

    unsigned int width = pg->surface_shape.clip_width;
    unsigned int height = pg->surface_shape.clip_height;
    pgraph_apply_anti_aliasing_factor(pg, &width, &height);
    width += pg->surface_shape.clip_x;
    height += pg->surface_shape.clip_y;

    DMAObject dma = nv_dma_load(d, pg->dma_color);
    hwaddr offset = pg->surface_color.offset;
    unsigned int pitch = pg->surface_color.pitch;
    hwaddr addr = dma.address + offset;
    size_t size = (size_t)height * pitch;

    if (dma.dma_class != NV_DMA_IN_MEMORY_CLASS || !width || !height ||
        width > MAX_SURFACE_DIMENSION || height > MAX_SURFACE_DIMENSION ||
        pitch < width * bpp || pitch % bpp || addr % bpp ||
        offset + size > dma.limit + 1 ||
        addr + size > memory_region_size(d->vram)) {
        return NULL;
    }

    MtlSurface *surface = pgraph_mtl_surface_get(d, addr);
    if (surface) {
        if (surface->format == format && surface->pitch == pitch &&
            surface->width >= width && surface->height >= height) {
            return surface;
        }
        evict_surface(d, surface);
    }

    MtlImage *image = mtl_image_create(r->backend, format, width, height);
    if (!image) {
        return NULL;
    }

    MtlSurface *other, *next;
    QTAILQ_FOREACH_SAFE(other, &r->surfaces, entry, next) {
        if (overlaps(other, addr, size)) {
            evict_surface(d, other);
        }
    }

    surface = g_new0(MtlSurface, 1);
    surface->vram_addr = addr;
    surface->size = size;
    surface->width = width;
    surface->height = height;
    surface->pitch = pitch;
    surface->bytes_per_pixel = bpp;
    surface->format = format;
    surface->upload_pending = true;
    surface->frame_time = pg->frame_time;
    surface->image = image;

    if (tcg_enabled()) {
        surface->access_cb = mem_access_callback_insert(
            qemu_get_cpu(0), d->vram, addr, size, &surface_access_callback, d);
    }

    QTAILQ_INSERT_HEAD(&r->surfaces, surface, entry);
    r->num_surfaces++;
    return surface;
}

void pgraph_mtl_clear_surface(NV2AState *d, uint32_t parameter)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (!(parameter & NV097_CLEAR_SURFACE_COLOR)) {
        r->stats.skipped_clears++; /* Depth/stencil only */
        return;
    }

    MtlSurface *surface = color_surface(d);
    if (!surface) {
        r->stats.skipped_clears++;
        return;
    }

    uint32_t rect_x = pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTX);
    uint32_t rect_y = pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTY);
    unsigned int xmin = GET_MASK(rect_x, NV_PGRAPH_CLEARRECTX_XMIN);
    unsigned int xmax = GET_MASK(rect_x, NV_PGRAPH_CLEARRECTX_XMAX);
    unsigned int ymin = GET_MASK(rect_y, NV_PGRAPH_CLEARRECTY_YMIN);
    unsigned int ymax = GET_MASK(rect_y, NV_PGRAPH_CLEARRECTY_YMAX);

    xmin = MIN(xmin, surface->width - 1);
    ymin = MIN(ymin, surface->height - 1);
    xmax = MAX(xmin, MIN(xmax, surface->width - 1));
    ymax = MAX(ymin, MIN(ymax, surface->height - 1));

    unsigned int width = xmax - xmin + 1;
    unsigned int height = ymax - ymin + 1;
    pgraph_apply_anti_aliasing_factor(pg, &xmin, &ymin);
    pgraph_apply_anti_aliasing_factor(pg, &width, &height);

    /* Metal rejects rectangles that leave the image */
    if (xmin >= surface->width || ymin >= surface->height) {
        return;
    }
    width = MIN(width, surface->width - xmin);
    height = MIN(height, surface->height - ymin);

    unsigned int channels =
        ((parameter & NV097_CLEAR_SURFACE_R) ? MTL_CHANNEL_R : 0) |
        ((parameter & NV097_CLEAR_SURFACE_G) ? MTL_CHANNEL_G : 0) |
        ((parameter & NV097_CLEAR_SURFACE_B) ? MTL_CHANNEL_B : 0) |
        ((parameter & NV097_CLEAR_SURFACE_A) ? MTL_CHANNEL_A : 0);
    /* 5:6:5 has no alpha to preserve */
    if (surface->format == MTL_IMAGE_B5G6R5) {
        channels |= MTL_CHANNEL_A;
    }

    float rgba[4];
    pgraph_get_clear_color(pg, rgba);

    /* No need to load pixels that are all about to be overwritten */
    if (xmin == 0 && ymin == 0 && width == surface->width &&
        height == surface->height && channels == MTL_CHANNEL_ALL) {
        surface->upload_pending = false;
    }
    pgraph_mtl_surface_upload_if_pending(d, surface);

    mtl_image_clear(r->backend, surface->image, xmin, ymin, width, height,
                    rgba, channels);

    surface->draw_dirty = true;
    surface->frame_time = pg->frame_time;
    pg->draw_time++;
    r->stats.clears++;
}

void pgraph_mtl_surface_flush(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface, *next;

    QTAILQ_FOREACH_SAFE(surface, &r->surfaces, entry, next) {
        evict_surface(d, surface);
    }
}

void pgraph_mtl_init_surfaces(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    QTAILQ_INIT(&r->surfaces);
    qemu_event_init(&r->downloads_complete, false);
    qemu_event_init(&r->dirty_surfaces_download_complete, false);
}

void pgraph_mtl_finalize_surfaces(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_surface_flush(container_of(pg, NV2AState, pgraph));
    qemu_event_destroy(&r->downloads_complete);
    qemu_event_destroy(&r->dirty_surfaces_download_complete);
}
