/*
 * Geforce NV2A PGRAPH Metal Renderer: color surfaces
 *
 * Follows the surface rules of the Vulkan renderer. Depth/stencil buffers are
 * drawn on the GPU and written back to video memory, packed as Z24S8 or Z16
 * words (fixed or float as drawn), when the CPU, a texture or a vertex buffer
 * reads there. The CPU writing a depth buffer is not copied to the GPU.
 *
 * With resolution scaling the GPU images are larger than the guest's (see
 * mtl_target_create); surface sizes and rectangles here stay in guest pixels.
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

#define MAX_NOTES 160

void pgraph_mtl_note(PGRAPHMtlState *r, const char *format, ...)
{
    if (g_hash_table_size(r->noted) >= MAX_NOTES) {
        return;
    }

    va_list args;
    va_start(args, format);
    char *line = g_strdup_vprintf(format, args);
    va_end(args);

    if (g_hash_table_contains(r->noted, line)) {
        g_free(line);
        return;
    }
    fprintf(stderr, "xemu_ios: metal: layout: %s\n", line);
    g_hash_table_add(r->noted, line);
}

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

static bool overlaps_retired(PGRAPHMtlState *r, hwaddr start, hwaddr len)
{
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &r->retired, entry) {
        if (overlaps(surface, start, len)) {
            return true;
        }
    }
    return false;
}

/*
 * Whether a range needs a queued write back to arrive: one overlaps a part of
 * it that none of the surfaces in keep covers.
 */
static bool needs_retired(PGRAPHMtlState *r, hwaddr start, hwaddr len,
                          MtlSurface *const *keep, unsigned int num_keep)
{
    MtlSurface *retired;

    QTAILQ_FOREACH(retired, &r->retired, entry) {
        if (!overlaps(retired, start, len)) {
            continue;
        }
        hwaddr at = MAX(start, retired->vram_addr);
        hwaddr end = MIN(start + len, retired->vram_addr + retired->size);
        bool moved = true;
        while (at < end && moved) {
            moved = false;
            for (unsigned int i = 0; i < num_keep; i++) {
                /* A level never drawn to is not copied: it is read */
                if (keep[i] && keep[i]->write_seq && keep[i]->vram_addr <= at &&
                    at < keep[i]->vram_addr + keep[i]->size) {
                    at = keep[i]->vram_addr + keep[i]->size;
                    moved = true;
                }
            }
        }
        if (at < end) {
            return true;
        }
    }
    return false;
}

static void free_retired(PGRAPHMtlState *r, MtlSurface *surface)
{
    if (tcg_enabled() && surface->access_cb) {
        mem_access_callback_remove_by_ref(qemu_get_cpu(0), surface->access_cb);
    }
    QTAILQ_REMOVE(&r->retired, surface, entry);
    g_free(surface);
}

void pgraph_mtl_wait(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface, *next;

    int64_t start = g_get_monotonic_time();
    mtl_backend_wait(r->backend);
    r->stats.gpu_waits++;
    r->stats.gpu_wait_us += g_get_monotonic_time() - start;

    QTAILQ_FOREACH_SAFE(surface, &r->retired, entry, next) {
        free_retired(r, surface);
    }
    r->retired_wanted = false;
}

void pgraph_mtl_end_frame(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface, *next;

    if (!r->frame_ahead) {
        pgraph_mtl_wait(d);
        return;
    }

    mtl_backend_end_frame(r->backend);

    /* Write backs from earlier frames have finished */
    QTAILQ_FOREACH_SAFE(surface, &r->retired, entry, next) {
        if (surface->retired_flip < r->guest_flips) {
            free_retired(r, surface);
        }
    }
}

void pgraph_mtl_surface_upload_if_pending(NV2AState *d, MtlSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!surface->upload_pending) {
        return;
    }

    int64_t start = g_get_monotonic_time();
    /* Queued after any write back to the same memory, so nothing to wait for */
    if (surface->swizzled) {
        mtl_image_load_swizzled(r->backend, surface->image, surface->vram_addr,
                                surface->bytes_per_pixel);
    } else {
        mtl_image_load(r->backend, surface->image, surface->vram_addr,
                       surface->pitch);
    }
    r->stats.upload_us += g_get_monotonic_time() - start;
    r->stats.uploads++;
    surface->upload_pending = false;
    surface->uniform = false;
    pgraph_mtl_trace(r, "upload %08x %ux%u", (unsigned)surface->vram_addr,
                     surface->width, surface->height);
}

/*
 * Copy a surface to video memory. It can be left to the GPU; the CPU must then
 * wait before it looks there.
 */
static void download_surface(NV2AState *d, MtlSurface *surface, bool wait)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    int64_t start = g_get_monotonic_time();

    pgraph_mtl_trace(r, "download %08x %ux%u", (unsigned)surface->vram_addr,
                     surface->width, surface->height);

    if (surface->swizzled) {
        mtl_image_store_swizzled(r->backend, surface->image,
                                 surface->vram_addr, surface->bytes_per_pixel);
    } else {
        mtl_image_store(r->backend, surface->image, surface->vram_addr,
                        surface->pitch);
    }
    if (wait) {
        pgraph_mtl_wait(d);
    }

    memory_region_set_client_dirty(d->vram, surface->vram_addr,
                                   surface->pitch * surface->height,
                                   DIRTY_MEMORY_VGA);
    memory_region_set_client_dirty(d->vram, surface->vram_addr,
                                   surface->pitch * surface->height,
                                   DIRTY_MEMORY_NV2A_TEX);

    r->stats.download_us += g_get_monotonic_time() - start;
    if (wait) {
        r->stats.downloads++;
    } else {
        r->stats.queued_stores++;
    }
    surface->download_pending = false;
    surface->draw_dirty = false;
}

static bool depth_overlaps(const MtlDepthSurface *depth, hwaddr start,
                           hwaddr len)
{
    return !(depth->vram_addr >= start + len ||
             start >= depth->vram_addr + depth->size);
}

float pgraph_mtl_w_scale(const MtlDepthSurface *depth)
{
    return depth->holds_w ?
               pgraph_glsl_w_depth_scale(depth->z24s8, depth->float_depth) :
               0.0f;
}

/* What a depth buffer stores for a guest depth of z / zmax */
static float stored_depth(const MtlDepthSurface *depth, float z)
{
    float scale = pgraph_mtl_w_scale(depth);

    z = MIN(MAX(z, 0.0f), 1.0f);
    return depth->holds_w ? scale / MAX(z, scale) - scale : z;
}

/*
 * Pack a depth buffer as the guest stores it and copy that to video memory.
 * As with color, it can be left to the GPU unless wait is set.
 */
static void download_depth(NV2AState *d, MtlDepthSurface *depth, bool wait)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    int64_t start = g_get_monotonic_time();
    unsigned int bpp = depth->z24s8 ? 4 : 2;
    unsigned int width = MIN(depth->width, depth->pitch / bpp);
    unsigned int height = depth->height;
    MtlImageFormat format = depth->z24s8 ? MTL_IMAGE_R32_UINT : MTL_IMAGE_R16;

    depth->download_pending = false;
    depth->draw_dirty = false;
    if (!width) {
        return;
    }

    if (depth->writeback &&
        (mtl_image_format(depth->writeback) != format ||
         depth->writeback_width != width ||
         depth->writeback_height != height)) {
        mtl_image_destroy(depth->writeback);
        depth->writeback = NULL;
    }
    if (!depth->writeback) {
        depth->writeback = mtl_target_create_scaled(
            r->backend, format, width, height,
            mtl_image_half_scale(depth->image));
        if (!depth->writeback) {
            return;
        }
        depth->writeback_width = width;
        depth->writeback_height = height;
    }

    pgraph_mtl_trace(r, "download depth %08x %ux%u%s",
                     (unsigned)depth->vram_addr, width, height,
                     depth->float_depth ? " float" : "");
    mtl_image_pack_depth(r->backend, depth->writeback, depth->image,
                         depth->float_depth, pgraph_mtl_w_scale(depth));
    if (depth->swizzled) {
        mtl_image_store_swizzled(r->backend, depth->writeback,
                                 depth->vram_addr, bpp);
    } else {
        mtl_image_store(r->backend, depth->writeback, depth->vram_addr,
                        depth->pitch);
    }
    if (wait) {
        r->stats.depth_waits++;
        pgraph_mtl_wait(d);
    }

    memory_region_set_client_dirty(d->vram, depth->vram_addr, depth->size,
                                   DIRTY_MEMORY_VGA);
    memory_region_set_client_dirty(d->vram, depth->vram_addr, depth->size,
                                   DIRTY_MEMORY_NV2A_TEX);
    r->stats.download_us += g_get_monotonic_time() - start;
    r->stats.depth_downloads++;
}

void pgraph_mtl_depth_download_if_dirty(NV2AState *d, MtlDepthSurface *depth)
{
    if (depth->draw_dirty) {
        download_depth(d, depth, true);
    }
}

/*
 * Write back the drawn depth buffers in a range whose last write came before
 * the given one, so that where a color target and a depth buffer share memory
 * the newer one lands last.
 */
static void download_depth_in_range(NV2AState *d, hwaddr start, hwaddr len,
                                    uint64_t before, bool wait)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlDepthSurface *depth;

    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (depth->draw_dirty && depth->write_seq < before &&
            depth_overlaps(depth, start, len)) {
            download_depth(d, depth, wait);
        }
    }
}

/* The newest write to a drawn color target in a range, 0 if none */
static uint64_t newest_dirty_color(PGRAPHMtlState *r, hwaddr start, hwaddr len)
{
    MtlSurface *surface;
    uint64_t newest = 0;

    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (surface->draw_dirty && overlaps(surface, start, len)) {
            newest = MAX(newest, surface->write_seq);
        }
    }
    return newest;
}

void pgraph_mtl_surface_download_if_dirty(NV2AState *d, MtlSurface *surface)
{
    if (surface->draw_dirty) {
        download_surface(d, surface, true);
    }
}

void pgraph_mtl_process_pending_downloads(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (depth->download_pending &&
            depth->write_seq < newest_dirty_color(r, depth->vram_addr,
                                                  depth->size)) {
            r->stats.cpu_downloads++;
            download_depth(d, depth, true);
        }
    }
    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (surface->download_pending) {
            r->stats.cpu_downloads++;
            download_surface(d, surface, true);
        }
    }
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (depth->download_pending) {
            r->stats.cpu_downloads++;
            download_depth(d, depth, true);
        }
    }
    if (r->retired_wanted) {
        r->stats.store_waits++;
        r->stats.cpu_store_waits++;
        pgraph_mtl_wait(d);
    }

    qatomic_set(&r->downloads_pending, false);
    qemu_event_set(&r->downloads_complete);
}

void pgraph_mtl_download_dirty_surfaces(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    hwaddr vram_size = memory_region_size(d->vram);

    download_depth_in_range(d, 0, vram_size,
                            newest_dirty_color(r, 0, vram_size), false);
    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        pgraph_mtl_surface_download_if_dirty(d, surface);
    }
    download_depth_in_range(d, 0, vram_size, UINT64_MAX, false);
    pgraph_mtl_wait(d);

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
        } else if (surface->incomplete) {
            surface->incomplete = false;
            r->stats.incomplete_reads++;
        }
    }
    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (!depth_overlaps(depth, addr, len)) {
            continue;
        }
        if (depth->draw_dirty) {
            depth->download_pending = true;
            wait_for_download = true;
        }
        if (write && !depth->cpu_write_noted) {
            depth->cpu_write_noted = true;
            pgraph_mtl_note(r, "CPU writes depth buffer %08x: not copied to "
                            "the GPU", (unsigned)depth->vram_addr);
        }
    }
    if (overlaps_retired(r, addr, len)) {
        r->retired_wanted = true;
        wait_for_download = true;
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

static void remove_surface(NV2AState *d, MtlSurface *surface, bool store_queued)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (r->pass_color == surface) {
        r->pass_color = NULL;
    }
    QTAILQ_REMOVE(&r->surfaces, surface, entry);
    r->num_surfaces--;
    r->surface_generation++;
    mtl_image_destroy(surface->image);
    mtl_image_destroy(surface->other_scale);

    if (store_queued) {
        surface->image = NULL;
        surface->other_scale = NULL;
        surface->retired_flip = r->guest_flips;
        QTAILQ_INSERT_TAIL(&r->retired, surface, entry);
        return;
    }
    if (tcg_enabled()) {
        mem_access_callback_remove_by_ref(qemu_get_cpu(0), surface->access_cb);
    }
    g_free(surface);
}

static void evict_surface(NV2AState *d, MtlSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    bool queued = false;

    pgraph_mtl_trace(r, "evict %08x %ux%u%s", (unsigned)surface->vram_addr,
                     surface->width, surface->height,
                     surface->draw_dirty ? " drawn" : "");
    if (surface->draw_dirty) {
        r->stats.evict_downloads += surface->swizzled;
        queued = true;
        download_surface(d, surface, false);
    }
    remove_surface(d, surface, queued);
}

/* Make video memory current for the CPU to read */
void pgraph_mtl_download_surfaces_in_range(NV2AState *d, hwaddr start,
                                           hwaddr len)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    download_depth_in_range(d, start, len, newest_dirty_color(r, start, len),
                            true);
    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (overlaps(surface, start, len)) {
            r->stats.read_downloads += surface->draw_dirty;
            pgraph_mtl_surface_download_if_dirty(d, surface);
        }
    }
    download_depth_in_range(d, start, len, UINT64_MAX, true);
    if (overlaps_retired(r, start, len)) {
        r->stats.store_waits++;
        pgraph_mtl_wait(d);
    }
}

void pgraph_mtl_download_surfaces_in_range_except(NV2AState *d, hwaddr start,
                                                  hwaddr len,
                                                  MtlSurface *const *keep,
                                                  unsigned int num_keep)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface;

    download_depth_in_range(d, start, len, newest_dirty_color(r, start, len),
                            true);
    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        bool kept = false;
        for (unsigned int i = 0; i < num_keep && !kept; i++) {
            kept = keep[i] == surface;
        }
        if (!kept && overlaps(surface, start, len)) {
            r->stats.read_downloads += surface->draw_dirty;
            pgraph_mtl_surface_download_if_dirty(d, surface);
        }
    }
    download_depth_in_range(d, start, len, UINT64_MAX, true);
    /*
     * The kept surfaces are copied from the GPU over whatever memory holds
     * there, so a write back that lands under them need not be waited for.
     */
    if (needs_retired(r, start, len, keep, num_keep)) {
        r->stats.store_waits++;
        pgraph_mtl_wait(d);
    } else if (overlaps_retired(r, start, len)) {
        r->stats.store_waits_avoided++;
    }
}

/*
 * Keep watching memory that a queued write back has yet to reach. The record
 * takes over the access callback that covers it, or has none when the owner of
 * that callback stays.
 */
static void retire_range(PGRAPHMtlState *r, hwaddr addr, hwaddr size,
                         MemAccessCallback *access_cb)
{
    MtlSurface *retired = g_new0(MtlSurface, 1);

    retired->vram_addr = addr;
    retired->size = size;
    retired->access_cb = access_cb;
    retired->retired_flip = r->guest_flips;
    QTAILQ_INSERT_TAIL(&r->retired, retired, entry);
}

/*
 * Drop a depth buffer, first writing it back if it was drawn. A queued write
 * back leaves a retired record behind that keeps watching the memory, as an
 * evicted color target does.
 */
static void remove_depth_surface(NV2AState *d, MtlDepthSurface *surface)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    bool queued = false;

    if (r->pass_depth == surface) {
        r->pass_depth = NULL;
    }
    if (surface->draw_dirty) {
        r->stats.evict_downloads++;
        queued = true;
        download_depth(d, surface, false);
    }
    /* An earlier queued write back may still be on its way */
    queued = queued || overlaps_retired(r, surface->vram_addr, surface->size);

    QTAILQ_REMOVE(&r->depth_surfaces, surface, entry);
    r->surface_generation++;
    mtl_image_destroy(surface->image);
    mtl_image_destroy(surface->writeback);
    for (int i = 0; i < MTL_DEPTH_PACKS; i++) {
        mtl_image_destroy(surface->packed[i]);
    }

    if (queued) {
        retire_range(r, surface->vram_addr, surface->size, surface->access_cb);
    } else if (surface->access_cb && tcg_enabled()) {
        mem_access_callback_remove_by_ref(qemu_get_cpu(0), surface->access_cb);
    }
    g_free(surface);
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

    MtlDepthSurface *depth, *next_depth;
    QTAILQ_FOREACH_SAFE(depth, &r->depth_surfaces, entry, next_depth) {
        if ((int)(d->pgraph.frame_time - depth->frame_time) >=
            MAX_SURFACE_FRAME_AGE) {
            remove_depth_surface(d, depth);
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
    /* Mapped like Vulkan (upstream 5c6c5501c7); the alpha bit is not forced */
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8:
        *format = MTL_IMAGE_BGRA8;
        *bpp = 4;
        return true;
    default:
        return false;
    }
}

/* The pixel size of the current render targets */
static bool target_size(PGRAPHState *pg, unsigned int *width,
                        unsigned int *height)
{
    bool swizzled = pg->surface_type == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE;

    if (swizzled) {
        *width = 1 << pg->surface_shape.log_width;
        *height = 1 << pg->surface_shape.log_height;
    } else {
        *width = pg->surface_shape.clip_width;
        *height = pg->surface_shape.clip_height;
    }
    pgraph_apply_anti_aliasing_factor(pg, width, height);
    if (!swizzled) {
        *width += pg->surface_shape.clip_x;
        *height += pg->surface_shape.clip_y;
    }

    return *width && *height && *width <= MAX_SURFACE_DIMENSION &&
           *height <= MAX_SURFACE_DIMENSION;
}

/*
 * Resolution scale of a new render target, in half steps.
 *
 * Small swizzled targets stay at guest size. They are the buffers of glow and
 * blur passes, which draw quads placed for guest pixel centres: scaled, the
 * first row and column fall outside the quad, keep old contents, and later
 * passes stretch those along the screen edges.
 */
#define MAX_UNSCALED_DIMENSION 256

static unsigned int target_half_scale(PGRAPHState *pg, bool swizzled,
                                      unsigned int width, unsigned int height)
{
    if (swizzled && width <= MAX_UNSCALED_DIMENSION &&
        height <= MAX_UNSCALED_DIMENSION) {
        return 2;
    }
    return pg->surface_scale_halved ? pg->surface_scale_factor :
                                      pg->surface_scale_factor * 2;
}

/*
 * Give a target an image at another resolution scale, when no pixel of the
 * old one matters: they are about to be replaced, or are all one color. The
 * old image is kept for the way back, as games that do this do it every frame.
 */
static bool rescale_surface(PGRAPHMtlState *r, MtlSurface *surface,
                            unsigned int half_scale, bool discarding)
{
    MtlImage *image = surface->other_scale;

    if (image && mtl_image_half_scale(image) != half_scale) {
        mtl_image_destroy(image);
        surface->other_scale = image = NULL;
    }
    if (!image) {
        image = mtl_target_create_scaled(r->backend, surface->format,
                                         surface->width, surface->height,
                                         half_scale);
        if (!image) {
            return false;
        }
    }
    if (!discarding) {
        mtl_image_clear(r->backend, image, 0, 0, surface->width,
                        surface->height, surface->clear_color,
                        MTL_CHANNEL_ALL);
    }
    surface->other_scale = surface->image;
    surface->image = image;
    return true;
}

/* Find or create the surface for the current color render target. */
static MtlSurface *color_surface(NV2AState *d, bool discarding)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    MtlImageFormat format;
    unsigned int bpp;

    bool swizzled = pg->surface_type == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE;
    unsigned int width, height;

    if (!color_format_info(pg->surface_shape.color_format, &format, &bpp)) {
        pgraph_mtl_note(r, "unsupported color format %u",
                        pg->surface_shape.color_format);
        return NULL;
    }
    if (!target_size(pg, &width, &height)) {
        return NULL;
    }

    DMAObject dma = nv_dma_load(d, pg->dma_color);
    hwaddr offset = pg->surface_color.offset;
    unsigned int pitch = swizzled ? width * bpp : pg->surface_color.pitch;
    hwaddr addr = dma.address + offset;
    size_t size = (size_t)height * pitch;

    if (dma.dma_class != NV_DMA_IN_MEMORY_CLASS ||
        pitch < width * bpp || pitch % bpp || addr % bpp ||
        offset + size > dma.limit + 1 ||
        addr + size > memory_region_size(d->vram)) {
        return NULL;
    }

    unsigned int half_scale = target_half_scale(pg, swizzled, width, height);
    MtlSurface *surface = pgraph_mtl_surface_get(d, addr);
    if (surface) {
        bool same_scale = mtl_image_half_scale(surface->image) == half_scale;
        /* A swizzled layout depends on the exact size */
        if (surface->format == format && surface->swizzled == swizzled &&
            surface->pitch == pitch &&
            (swizzled ? surface->width == width && surface->height == height :
                        surface->width >= width &&
                            surface->height >= height)) {
            return surface;
        }
        /*
         * Only the layout differs, and no pixel depends on it: either all are
         * about to be replaced, or all are one color.
         */
        if (surface->format == format && surface->swizzled != swizzled &&
            surface->width == width && surface->height == height &&
            surface->pitch == pitch &&
            (discarding || (surface->uniform && !surface->upload_pending)) &&
            (same_scale ||
             (r->rescale_layouts &&
              rescale_surface(r, surface, half_scale, discarding)))) {
            surface->swizzled = swizzled;
            r->surface_generation++;
            r->stats.layout_changes++;
            r->stats.rescaled_changes += !same_scale;
            return surface;
        }
        pgraph_mtl_note(r, "target %08x changes from %ux%u pitch %u%s to "
                        "%ux%u pitch %u%s", (unsigned)addr, surface->width,
                        surface->height, surface->pitch,
                        surface->swizzled ? " swizzled" : "", width, height,
                        pitch, swizzled ? " swizzled" : "");
        evict_surface(d, surface);
    }

    MtlImage *image = mtl_target_create_scaled(r->backend, format, width,
                                               height, half_scale);
    if (!image) {
        return NULL;
    }

    MtlSurface *other, *next;
    QTAILQ_FOREACH_SAFE(other, &r->surfaces, entry, next) {
        if (overlaps(other, addr, size)) {
            pgraph_mtl_note(r, "target %08x %ux%u pitch %u evicts overlapping "
                            "%08x %ux%u pitch %u", (unsigned)addr, width,
                            height, pitch, (unsigned)other->vram_addr,
                            other->width, other->height, other->pitch);
            evict_surface(d, other);
        }
    }

    /*
     * The new target starts from video memory: bring drawn depth there. The
     * upload is queued behind it, so only the CPU has to wait, if it looks.
     */
    MtlDepthSurface *drawn;
    QTAILQ_FOREACH(drawn, &r->depth_surfaces, entry) {
        if (drawn->draw_dirty && depth_overlaps(drawn, addr, size)) {
            download_depth(d, drawn, false);
            /* The depth buffer's own callback keeps covering it */
            retire_range(r, drawn->vram_addr, drawn->size, NULL);
            r->stats.depth_saves_queued++;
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
    surface->swizzled = swizzled;
    surface->upload_pending = true;
    surface->frame_time = pg->frame_time;
    surface->image = image;

    if (tcg_enabled()) {
        surface->access_cb = mem_access_callback_insert(
            qemu_get_cpu(0), d->vram, addr, size, &surface_access_callback, d);
    }

    pgraph_mtl_note(r, "color target %08x %ux%u pitch %u bpp %u%s%s",
                    (unsigned)addr, width, height, pitch, bpp,
                    swizzled ? " swizzled" : "",
                    half_scale == 2 ? "" : " scaled");

    QTAILQ_INSERT_HEAD(&r->surfaces, surface, entry);
    r->num_surfaces++;
    r->surface_generation++;
    return surface;
}

static bool has_zeta_format(PGRAPHState *pg)
{
    return pg->surface_shape.zeta_format == NV097_SET_SURFACE_FORMAT_ZETA_Z16 ||
           pg->surface_shape.zeta_format ==
               NV097_SET_SURFACE_FORMAT_ZETA_Z24S8;
}

static bool is_shadow_map(const PGRAPHMtlState *r, hwaddr addr)
{
    for (int i = 0; i < ARRAY_SIZE(r->shadow_maps); i++) {
        if (r->shadow_maps[i] == addr) {
            return true;
        }
    }
    return false;
}

void pgraph_mtl_note_shadow_map(PGRAPHMtlState *r, hwaddr addr)
{
    if (!is_shadow_map(r, addr)) {
        r->shadow_maps[r->next_shadow_map++ % ARRAY_SIZE(r->shadow_maps)] =
            addr;
    }
}

/* Find or create the current depth buffer, at least width by height. */
static MtlDepthSurface *depth_surface(NV2AState *d, unsigned int width,
                                      unsigned int height, bool has_color)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (!has_zeta_format(pg)) {
        return NULL;
    }

    DMAObject dma = nv_dma_load(d, pg->dma_zeta);
    hwaddr addr = dma.address + pg->surface_zeta.offset;
    if (dma.dma_class != NV_DMA_IN_MEMORY_CLASS ||
        addr >= memory_region_size(d->vram)) {
        return NULL;
    }

    bool swizzled = pg->surface_type == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE;
    bool z24s8 = pg->surface_shape.zeta_format ==
                 NV097_SET_SURFACE_FORMAT_ZETA_Z24S8;

    MtlDepthSurface *surface;
    QTAILQ_FOREACH(surface, &r->depth_surfaces, entry) {
        if (surface->vram_addr == addr) {
            break;
        }
    }

    unsigned int half_scale = target_half_scale(pg, swizzled, width, height);
    /*
     * A shadow map drawn alone stays at guest size: scaled up it looks the
     * same and costs much more. A color target beside it needs the same
     * scale, and games read the screen's own depth buffer the same way, so
     * only square ones count.
     */
    if (!has_color && width == height && half_scale > 2 &&
        is_shadow_map(r, addr)) {
        half_scale = 2;
        pgraph_mtl_note(r, "shadow map %08x %ux%u drawn at guest size",
                        (unsigned)addr, width, height);
    }

    /* A swizzled layout depends on the exact size */
    if (surface &&
        (mtl_image_half_scale(surface->image) != half_scale ||
         surface->width < width || surface->height < height ||
         (swizzled && (surface->width != width ||
                       surface->height != height)))) {
        remove_depth_surface(d, surface);
        surface = NULL;
    }

    if (!surface) {
        MtlImage *image = mtl_target_create_scaled(
            r->backend, MTL_IMAGE_DEPTH_STENCIL, width, height, half_scale);
        if (!image) {
            return NULL;
        }
        surface = g_new0(MtlDepthSurface, 1);
        surface->vram_addr = addr;
        surface->width = width;
        surface->height = height;
        surface->image = image;
        surface->z24s8 = z24s8;
        surface->swizzled = swizzled;
        surface->float_depth = pg->surface_shape.z_format;
        /* New images are cleared to 1 */
        surface->uniform = true;
        surface->clear_value = 1.0f;
        QTAILQ_INSERT_HEAD(&r->depth_surfaces, surface, entry);
        r->surface_generation++;
    }

    /*
     * The layout in video memory. The GPU copy is kept when it changes; what
     * was drawn in the old layout is written back in it first.
     */
    unsigned int bpp = z24s8 ? 4 : 2;
    unsigned int pitch = swizzled ? surface->width * bpp :
                                    pg->surface_zeta.pitch;
    size_t size = (size_t)pitch * surface->height;
    if (size > memory_region_size(d->vram) - addr) {
        size = memory_region_size(d->vram) - addr;
        pitch = MIN(pitch, size / surface->height);
    }
    if (surface->pitch != pitch || surface->z24s8 != z24s8 ||
        surface->swizzled != swizzled || !surface->size) {
        if (surface->draw_dirty) {
            /* Queued: the old range stays watched until the GPU gets there */
            download_depth(d, surface, false);
            r->stats.depth_saves_queued++;
            retire_range(r, surface->vram_addr, surface->size, NULL);
        }
        if (surface->access_cb &&
            overlaps_retired(r, surface->vram_addr, surface->size)) {
            retire_range(r, surface->vram_addr, surface->size,
                         surface->access_cb);
            surface->access_cb = NULL;
        }
        if (surface->size) {
            r->stats.layout_changes++;
        }
        surface->pitch = pitch;
        surface->size = size;
        surface->z24s8 = z24s8;
        surface->swizzled = swizzled;
        if (tcg_enabled() && r->depth_writeback) {
            if (surface->access_cb) {
                mem_access_callback_remove_by_ref(qemu_get_cpu(0),
                                                  surface->access_cb);
                surface->access_cb = NULL;
            }
        }
        if (tcg_enabled() && r->depth_writeback && size) {
            surface->access_cb = mem_access_callback_insert(
                qemu_get_cpu(0), d->vram, addr, size, &surface_access_callback,
                d);
        }
        pgraph_mtl_note(r, "depth buffer %08x %ux%u pitch %u %s%s",
                        (unsigned)addr, surface->width, surface->height, pitch,
                        z24s8 ? "Z24S8" : "Z16", swizzled ? " swizzled" : "");
    }

    surface->frame_time = pg->frame_time;
    return surface;
}

/*
 * Find the render targets for a draw. Sets the surface dimensions that the
 * shader uniforms are computed from.
 */
bool pgraph_mtl_bind_targets(NV2AState *d, bool want_color, bool want_zeta,
                             MtlSurface **color, MtlImage **depth,
                             unsigned int *width, unsigned int *height)
{
    PGRAPHState *pg = &d->pgraph;

    pg->surface_shape.z_format =
        GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER),
                 NV_PGRAPH_SETUPRASTER_Z_FORMAT);

    *color = NULL;
    *depth = NULL;

    if (want_color) {
        *color = color_surface(d, false);
        if (!*color) {
            return false;
        }
        *width = (*color)->width;
        *height = (*color)->height;
    } else if (!target_size(pg, width, height)) {
        return false;
    }

    pg->mtl_renderer_state->bound_depth = NULL;
    if (want_zeta) {
        MtlDepthSurface *zeta = depth_surface(d, *width, *height,
                                              *color != NULL);
        if (zeta) {
            *depth = zeta->image;
            pg->mtl_renderer_state->bound_depth = zeta;
        }
    }

    if (!*color && !*depth) {
        return false;
    }
    pg->mtl_renderer_state->stats.swizzled_targets +=
        pg->surface_type == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE;

    pg->surface_binding_dim.width = *width;
    pg->surface_binding_dim.clip_x = pg->surface_shape.clip_x;
    pg->surface_binding_dim.clip_width = pg->surface_shape.clip_width;
    pg->surface_binding_dim.height = *height;
    pg->surface_binding_dim.clip_y = pg->surface_shape.clip_y;
    pg->surface_binding_dim.clip_height = pg->surface_shape.clip_height;
    return true;
}

bool pgraph_mtl_prepare_depth(NV2AState *d, bool z_perspective)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    MtlDepthSurface *depth = r->bound_depth;

    if (!pgraph_glsl_host_depth_only()) {
        return false;
    }

    /*
     * The first draw after a clear decides, and the clear is done again for
     * it if needed. A buffer used with both kinds of depth between two clears
     * stores w from then on, also for ordinary depth (pgraph_glsl_gen_vsh);
     * what was already drawn when that shows is wrong until the next clear.
     */
    bool holds_w = depth->holds_w;
    if (z_perspective) {
        holds_w = true;
        if (!depth->holds_w && depth->tested) {
            depth->mixed = true;
            pgraph_mtl_note(r, "depth buffer %08x mixes z and w",
                            (unsigned)depth->vram_addr);
        }
    } else if (depth->uniform && !depth->tested && !depth->mixed) {
        holds_w = false;
    }
    depth->tested = true;

    if (holds_w != depth->holds_w) {
        depth->holds_w = holds_w;
        if (holds_w) {
            pgraph_mtl_note(r, "depth buffer %08x stores w",
                            (unsigned)depth->vram_addr);
        }
        if (depth->uniform) {
            depth->float_depth = pg->surface_shape.z_format;
            mtl_image_clear_depth(
                r->backend, depth->image, 0, 0, depth->width, depth->height,
                true, stored_depth(depth, depth->clear_value), false, 0);
        }
    }
    return holds_w;
}

void pgraph_mtl_mark_drawn(NV2AState *d, MtlSurface *color, bool color_write,
                           bool depth_write)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (depth_write && r->bound_depth) {
        MtlDepthSurface *depth = r->bound_depth;
        depth->write_seq = ++r->write_seq;
        depth->draw_dirty = r->depth_writeback;
        depth->float_depth = d->pgraph.surface_shape.z_format;
    }
    if (color) {
        if (color_write) {
            color->uniform = false;
            color->write_seq = ++r->write_seq;
        }
        color->draw_dirty |= color_write;
        color->frame_time = d->pgraph.frame_time;
    }
}

/* The clear rectangle, within a target of the given size */
static bool clear_rect(PGRAPHState *pg, unsigned int target_width,
                       unsigned int target_height, unsigned int *x,
                       unsigned int *y, unsigned int *width,
                       unsigned int *height)
{
    uint32_t rect_x = pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTX);
    uint32_t rect_y = pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTY);
    unsigned int xmin = GET_MASK(rect_x, NV_PGRAPH_CLEARRECTX_XMIN);
    unsigned int xmax = GET_MASK(rect_x, NV_PGRAPH_CLEARRECTX_XMAX);
    unsigned int ymin = GET_MASK(rect_y, NV_PGRAPH_CLEARRECTY_YMIN);
    unsigned int ymax = GET_MASK(rect_y, NV_PGRAPH_CLEARRECTY_YMAX);

    xmin = MIN(xmin, target_width - 1);
    ymin = MIN(ymin, target_height - 1);
    xmax = MAX(xmin, MIN(xmax, target_width - 1));
    ymax = MAX(ymin, MIN(ymax, target_height - 1));

    *width = xmax - xmin + 1;
    *height = ymax - ymin + 1;
    *x = xmin;
    *y = ymin;
    pgraph_apply_anti_aliasing_factor(pg, x, y);
    pgraph_apply_anti_aliasing_factor(pg, width, height);

    /* Metal rejects rectangles that leave the image */
    if (*x >= target_width || *y >= target_height) {
        return false;
    }
    *width = MIN(*width, target_width - *x);
    *height = MIN(*height, target_height - *y);
    return true;
}

/* Whether a clear replaces every channel of every pixel of the color target */
static bool clears_whole_target(PGRAPHState *pg, uint32_t parameter)
{
    unsigned int target_width, target_height, x, y, width, height;

    return (parameter & NV097_CLEAR_SURFACE_COLOR) ==
               NV097_CLEAR_SURFACE_COLOR &&
           target_size(pg, &target_width, &target_height) &&
           clear_rect(pg, target_width, target_height, &x, &y, &width,
                      &height) &&
           !x && !y && width == target_width && height == target_height;
}

static bool clear_color(NV2AState *d, uint32_t parameter, MtlSurface *surface)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    unsigned int x, y, width, height;

    if (!clear_rect(pg, surface->width, surface->height, &x, &y, &width,
                    &height)) {
        return false;
    }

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
    bool whole = x == 0 && y == 0 && width == surface->width &&
                 height == surface->height && channels == MTL_CHANNEL_ALL;
    if (whole) {
        surface->upload_pending = false;
    }
    pgraph_mtl_surface_upload_if_pending(d, surface);

    mtl_image_clear(r->backend, surface->image, x, y, width, height, rgba,
                    channels);

    surface->draw_dirty = true;
    surface->uniform = whole;
    surface->incomplete &= !whole;
    memcpy(surface->clear_color, rgba, sizeof(rgba));
    surface->write_seq = ++r->write_seq;
    surface->frame_time = pg->frame_time;
    return true;
}

static bool clear_zeta(NV2AState *d, uint32_t parameter,
                       const MtlSurface *color)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    unsigned int target_width, target_height, x, y, width, height;

    if (color) {
        target_width = color->width;
        target_height = color->height;
    } else if (!target_size(pg, &target_width, &target_height)) {
        return false;
    }

    MtlDepthSurface *surface = depth_surface(d, target_width, target_height,
                                            color != NULL);
    if (!surface || !clear_rect(pg, target_width, target_height, &x, &y,
                                &width, &height)) {
        return false;
    }

    pg->surface_shape.z_format =
        GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER),
                 NV_PGRAPH_SETUPRASTER_Z_FORMAT);

    float depth;
    int stencil;
    pgraph_get_clear_depth_stencil_value(pg, &depth, &stencil);

    if (parameter & NV097_CLEAR_SURFACE_Z) {
        if (x == 0 && y == 0 && width >= surface->width &&
            height >= surface->height) {
            surface->uniform = true;
            surface->tested = false;
            surface->clear_value = depth;
        } else if (depth != surface->clear_value) {
            surface->uniform = false;
        }
    }
    surface->float_depth = pg->surface_shape.z_format;
    mtl_image_clear_depth(r->backend, surface->image, x, y, width, height,
                          parameter & NV097_CLEAR_SURFACE_Z,
                          stored_depth(surface, depth),
                          (parameter & NV097_CLEAR_SURFACE_STENCIL) &&
                              pg->surface_shape.zeta_format ==
                                  NV097_SET_SURFACE_FORMAT_ZETA_Z24S8,
                          stencil);
    surface->write_seq = ++r->write_seq;
    surface->draw_dirty = r->depth_writeback;
    return true;
}

void pgraph_mtl_clear_surface(NV2AState *d, uint32_t parameter)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    bool cleared = false;
    MtlSurface *color = NULL;

    if (parameter & NV097_CLEAR_SURFACE_COLOR) {
        color = color_surface(d, clears_whole_target(pg, parameter));
        if (color) {
            cleared |= clear_color(d, parameter, color);
        }
    }

    if (parameter & (NV097_CLEAR_SURFACE_Z | NV097_CLEAR_SURFACE_STENCIL)) {
        cleared |= clear_zeta(d, parameter, color);
    }

    if (r->trace.active) {
        DMAObject zeta = nv_dma_load(d, pg->dma_zeta);
        pgraph_mtl_trace(r, "clear 0x%x color %08x zeta %08x x %08x y %08x "
                         "value %08x zvalue %08x%s", parameter,
                         color ? (unsigned)color->vram_addr : 0,
                         (unsigned)(zeta.address + pg->surface_zeta.offset),
                         pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTX),
                         pgraph_reg_r(pg, NV_PGRAPH_CLEARRECTY),
                         pgraph_reg_r(pg, NV_PGRAPH_COLORCLEARVALUE),
                         pgraph_reg_r(pg, NV_PGRAPH_ZSTENCILCLEARVALUE),
                         cleared ? "" : " skipped");
    }

    if (cleared) {
        pg->draw_time++;
        r->stats.clears++;
    } else {
        r->stats.skipped_clears++;
    }
}

void pgraph_mtl_surface_flush(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface, *next;

    QTAILQ_FOREACH_SAFE(surface, &r->surfaces, entry, next) {
        evict_surface(d, surface);
    }

    MtlDepthSurface *depth, *next_depth;
    QTAILQ_FOREACH_SAFE(depth, &r->depth_surfaces, entry, next_depth) {
        remove_depth_surface(d, depth);
    }
    pgraph_mtl_wait(d);
}

void pgraph_mtl_init_surfaces(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    r->noted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    QTAILQ_INIT(&r->surfaces);
    QTAILQ_INIT(&r->retired);
    QTAILQ_INIT(&r->depth_surfaces);
    qemu_event_init(&r->downloads_complete, false);
    qemu_event_init(&r->dirty_surfaces_download_complete, false);
}

void pgraph_mtl_finalize_surfaces(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_surface_flush(container_of(pg, NV2AState, pgraph));
    g_hash_table_destroy(r->noted);
    pgraph_mtl_trace_finalize(r);
    qemu_event_destroy(&r->downloads_complete);
    qemu_event_destroy(&r->dirty_surfaces_download_complete);
}
