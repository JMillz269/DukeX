/*
 * Geforce NV2A PGRAPH Metal Renderer
 *
 * Phase 4a of the native Metal backend: surfaces, clears, image blits, showing
 * the guest framebuffer and textured draws with depth and stencil testing. A
 * small pulsing square marks that this renderer is active.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "qapi/error.h"
#include "ui/xemu-widescreen.h"

bool xemu_ios_vulkan_presenter_enabled(void);
void *xemu_ios_get_metal_layer(void);
void *xemu_ios_copy_external_metal_layer(void);
void xemu_ios_release_metal_layer(void *layer);
void xemu_ios_configure_presenter_metal_layer(void *metal_layer);

#define STATS_INTERVAL_US (5 * G_USEC_PER_SEC)

static void pgraph_mtl_log_stats(PGRAPHMtlState *r)
{
    MtlStats *s = &r->stats;
    int64_t now = g_get_monotonic_time();
    int64_t elapsed = now - s->start_us;

    if (elapsed < STATS_INTERVAL_US) {
        return;
    }

    double seconds = elapsed / (double)G_USEC_PER_SEC;
    unsigned int attempts = s->presents + s->failed_presents + s->skipped_presents;

    fprintf(stderr,
            "xemu_ios: metal: %.1fs presents=%.1f/s guest_flips=%.1f/s "
            "draws=%u clears=%u skipped_clears=%u blits=%u surfaces=%u "
            "failed_presents=%u frame_ahead=%d\n",
            seconds, s->presents / seconds, s->flips / seconds, s->draws,
            s->clears, s->skipped_clears, s->blits, r->num_surfaces,
            s->failed_presents, r->frame_ahead);
    fprintf(stderr,
            "xemu_ios: metal: present_block=%.1f%% (avg %.2fms) "
            "uploads=%u/%.0fms downloads=%u/%.0fms flip_wait=%.0fms "
            "vram_presents=%u blank_presents=%u skipped_presents=%.1f/s\n",
            100.0 * s->present_us / elapsed,
            attempts ? s->present_us / 1000.0 / attempts : 0.0,
            s->uploads, s->upload_us / 1000.0,
            s->downloads, s->download_us / 1000.0,
            s->flip_wait_us / 1000.0,
            s->vram_presents, s->blank_presents,
            s->skipped_presents / seconds);
    fprintf(stderr,
            "xemu_ios: metal: draw: drawn=%u no_target=%u no_shader=%u "
            "bad_vertices=%u cpu=%.1f%% vertex_data=%.1fMiB\n",
            s->drawn, s->no_target, s->no_shader, s->bad_vertices,
            100.0 * s->draw_us / elapsed,
            s->vertex_bytes / (1024.0 * 1024.0));
    fprintf(stderr,
            "xemu_ios: metal: shaders: new_states=%u vsh=%u psh=%u "
            "failed=%u build=%.0fms pipelines=%u failed=%u "
            "pipeline_build=%.0fms | total states=%u pipelines=%u "
            "failed_shaders=%u failed_pipelines=%u\n",
            s->shader_states, s->vertex_shaders, s->fragment_shaders,
            s->failed_shaders, s->shader_us / 1000.0, s->pipelines,
            s->failed_pipelines, s->pipeline_us / 1000.0,
            g_hash_table_size(r->programs), g_hash_table_size(r->pipelines),
            r->total_failed_shaders, r->total_failed_pipelines);

    fprintf(stderr,
            "xemu_ios: metal: textures: uploads=%u/%.1fMiB/%.0fms cached=%u/"
            "%.0fMiB from_surface=%u copies=%u from_depth=%u "
            "depth_unsupported=%u "
            "unsupported=%u stand_in=%u mip_targets=%u/%u\n",
            s->texture_uploads,
            s->texture_upload_bytes / (1024.0 * 1024.0),
            s->texture_us / 1000.0, g_hash_table_size(r->textures),
            r->texture_bytes / (1024.0 * 1024.0), s->surface_textures,
            s->surface_copies, s->depth_packs, s->depth_textures,
            s->unsupported_textures,
            s->missing_textures,
            s->composite_textures, s->composite_copies);
    fprintf(stderr,
            "xemu_ios: metal: surface_io: downloads_evict=%u downloads_cpu=%u "
            "downloads_read=%u swizzled_target_draws=%u queued_stores=%u "
            "store_waits=%u layout_changes=%u\n",
            s->evict_downloads, s->cpu_downloads, s->read_downloads,
            s->swizzled_targets, s->queued_stores, s->store_waits,
            s->layout_changes);

    fprintf(stderr,
            "xemu_ios: metal: shader_cache: hits=%u misses=%u "
            "translate=%.0fms compile=%.0fms\n",
            s->cache_hits, s->cache_misses, s->translate_us / 1000.0,
            s->compile_us / 1000.0);

    memset(s, 0, sizeof(*s));
    s->start_us = now;
}

/*
 * The guest may show a framebuffer that nothing rendered to, for example one
 * written by the CPU. Copy it out of video memory.
 */
static MtlImage *framebuffer_from_vram(NV2AState *d, unsigned int pitch,
                                       unsigned int *width_out,
                                       unsigned int *height_out)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlImageFormat format;
    unsigned int bytes_per_pixel;

    switch (d->vga.get_bpp(&d->vga)) {
    case 32:
        format = MTL_IMAGE_BGRA8;
        bytes_per_pixel = 4;
        break;
    case 16:
        format = MTL_IMAGE_B5G6R5;
        bytes_per_pixel = 2;
        break;
    case 15:
        format = MTL_IMAGE_BGR5A1;
        bytes_per_pixel = 2;
        break;
    default:
        return NULL;
    }

    int width = 0, height = 0;
    d->vga.get_resolution(&d->vga, &width, &height);

    /* Interlaced mode, used only in 1080i */
    if (d->vga.cr[NV_PRMCIO_INTERLACE_MODE] !=
        NV_PRMCIO_INTERLACE_MODE_DISABLED) {
        height *= 2;
    }

    hwaddr addr = d->pcrtc.start;
    if (!addr || width <= 0 || height <= 0 || width > 4096 || height > 4096 ||
        pitch < width * bytes_per_pixel || pitch % bytes_per_pixel ||
        addr % bytes_per_pixel ||
        addr + (hwaddr)pitch * height > memory_region_size(d->vram)) {
        return NULL;
    }

    if (!r->vram_image || r->vram_image_format != format ||
        r->vram_image_width != (unsigned int)width ||
        r->vram_image_height != (unsigned int)height) {
        mtl_image_destroy(r->vram_image);
        r->vram_image = mtl_image_create(r->backend, format, width, height);
        r->vram_image_format = format;
        r->vram_image_width = width;
        r->vram_image_height = height;
    }
    if (!r->vram_image) {
        return NULL;
    }

    mtl_image_load(r->backend, r->vram_image, addr, pitch);
    *width_out = width;
    *height_out = height;
    return r->vram_image;
}

static float display_aspect(unsigned int width, unsigned int height)
{
    const char *env = getenv("XEMU_IOS_PRESENTER_ASPECT");

    if (env) {
        if (!strcmp(env, "16:9")) {
            return 16.0f / 9.0f;
        }
        if (!strcmp(env, "4:3")) {
            return 4.0f / 3.0f;
        }
        if (!strcmp(env, "native") && width && height) {
            return width / (float)height;
        }
    }
    return xemu_get_widescreen() ? 16.0f / 9.0f : 4.0f / 3.0f;
}

static bool present_unlocked(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_PRESENT_UNLOCKED");
        cached = !(v && v[0] == '0');
    }
    return cached;
}

static bool present_on_change(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_PRESENT_ON_CHANGE");
        cached = !(v && v[0] == '0');
    }
    return cached;
}

/* Re-present an unchanged image at least this often, in case a change was
 * not seen (for example the layer was resized). */
#define PRESENT_REFRESH_US 100000

/*
 * The app asks for a present every display refresh (60 a second), but most
 * games draw 30 frames a second, so half the presents showed the image the
 * screen already had. Skip those: the screen keeps showing the last image,
 * so what is visible is the same, with less GPU and display work.
 */
static bool present_would_repeat(NV2AState *d, PGRAPHMtlState *r)
{
    VGADisplayParams params;
    hwaddr addr;
    double dw, dh;

    if (!present_on_change() || !r->last_present.valid) {
        return false;
    }
    if (g_get_monotonic_time() - r->last_present.time_us >=
        PRESENT_REFRESH_US) {
        return false;
    }

    d->vga.get_params(&d->vga, &params);
    addr = d->pcrtc.start + params.line_offset;
    MtlSurface *surface = pgraph_mtl_surface_get_within(d, addr);
    if (!surface || surface->swizzled || surface->upload_pending) {
        /* Drawn by the CPU in memory (or not known): always present. */
        return false;
    }
    mtl_backend_layer_drawable_size(r->backend, &dw, &dh);
    return surface == r->last_present.surface &&
           surface->write_seq == r->last_present.write_seq &&
           addr == r->last_present.addr &&
           surface->width == r->last_present.width &&
           surface->height == r->last_present.height &&
           display_aspect(surface->width, surface->height) ==
               r->last_present.aspect &&
           dw == r->last_present.drawable_width &&
           dh == r->last_present.drawable_height;
}

static void pgraph_mtl_present(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    int64_t start = g_get_monotonic_time();

    VGADisplayParams params;
    d->vga.get_params(&d->vga, &params);

    MtlImage *image = NULL;
    unsigned int width = 0, height = 0;
    bool from_vram = false;
    bool unlock = present_unlocked();
    bool wait_for_gpu = false;

    /* The app may have made a new layer (a new game session). */
    void *current_layer = xemu_ios_copy_external_metal_layer();
    if (current_layer) {
        if (mtl_backend_set_layer(r->backend, current_layer)) {
            r->last_present.valid = false;
            xemu_ios_configure_presenter_metal_layer(current_layer);
            fprintf(stderr, "xemu_ios: metal: presenting to new layer %p\n",
                    current_layer);
        }
        xemu_ios_release_metal_layer(current_layer);
    }

    if (present_would_repeat(d, r)) {
        r->stats.skipped_presents++;
        /*
         * Keep the CPU-waits-for-GPU point of a present when frame ahead is
         * off: removing waits caused frame drops elsewhere (Neroli).
         */
        if (!r->frame_ahead) {
            bool unlock_wait = present_unlocked();
            if (unlock_wait) {
                NV2A_PG_RELEASE();
                qemu_mutex_unlock(&pg->lock);
            }
            mtl_backend_wait(r->backend);
            if (unlock_wait) {
                qemu_mutex_lock(&pg->lock);
                NV2A_PG_OWNER(3);
            }
        }
        r->stats.present_us += g_get_monotonic_time() - start;
        pgraph_mtl_log_stats(r);
        return;
    }

    /*
     * Waiting for a free drawable can take most of a display refresh. The
     * guest CPU reads and writes PGRAPH registers (its vblank interrupt
     * handler does, 60 times a second), so do not hold pg->lock meanwhile.
     * Only this (PFIFO) thread uses the Metal backend and frees surfaces, so
     * nothing it relies on changes while the lock is dropped.
     */
    if (unlock) {
        NV2A_PG_RELEASE();
        qemu_mutex_unlock(&pg->lock);
    }
    void *drawable = mtl_backend_acquire_drawable(r->backend);
    if (unlock) {
        qemu_mutex_lock(&pg->lock);
        NV2A_PG_OWNER(3);
    }

    MtlSurface *surface = pgraph_mtl_surface_get_within(
        d, d->pcrtc.start + params.line_offset);
    if (surface && !surface->swizzled) {
        surface->frame_time = pg->frame_time;
        pgraph_mtl_surface_upload_if_pending(d, surface);
        image = surface->image;
        width = surface->width;
        height = surface->height;
    } else {
        image = framebuffer_from_vram(d, params.line_offset, &width, &height);
        from_vram = image != NULL;
    }

    pgraph_mtl_trace(r, "present %08x %ux%u from %s",
                     (unsigned)(d->pcrtc.start + params.line_offset), width,
                     height, from_vram ? "memory" : "target");

    float aspect = display_aspect(width, height);
    if (mtl_backend_present_drawable(r->backend, drawable, image, aspect,
                                     &wait_for_gpu)) {
        r->stats.presents++;
        r->stats.vram_presents += from_vram;
        r->stats.blank_presents += image == NULL;

        /* Remember a target's image; memory and blank images always present. */
        r->last_present.valid = !from_vram && image != NULL;
        r->last_present.surface = surface;
        r->last_present.write_seq = surface ? surface->write_seq : 0;
        r->last_present.addr = d->pcrtc.start + params.line_offset;
        r->last_present.width = width;
        r->last_present.height = height;
        r->last_present.aspect = aspect;
        mtl_backend_layer_drawable_size(r->backend,
                                        &r->last_present.drawable_width,
                                        &r->last_present.drawable_height);
        r->last_present.time_us = g_get_monotonic_time();
    } else {
        r->stats.failed_presents++;
        r->last_present.valid = false;
    }

    /* The CPU still waits for the GPU here (unless frame ahead is on). */
    if (wait_for_gpu) {
        if (unlock) {
            NV2A_PG_RELEASE();
            qemu_mutex_unlock(&pg->lock);
        }
        mtl_backend_wait(r->backend);
        if (unlock) {
            qemu_mutex_lock(&pg->lock);
            NV2A_PG_OWNER(3);
        }
    }

    /* Includes the wait for a drawable and for the GPU */
    r->stats.present_us += g_get_monotonic_time() - start;
    pgraph_mtl_log_stats(r);
}

static void pgraph_mtl_sync(NV2AState *d)
{
    pgraph_mtl_present(d);
    qatomic_set(&d->pgraph.sync_pending, false);
    qemu_event_set(&d->pgraph.sync_complete);
}

static void pgraph_mtl_flush(NV2AState *d)
{
    pgraph_mtl_surface_flush(d);
    qatomic_set(&d->pgraph.flush_pending, false);
    qemu_event_set(&d->pgraph.flush_complete);
}

static void pgraph_mtl_process_pending(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (qatomic_read(&r->downloads_pending) ||
        qatomic_read(&r->download_dirty_surfaces_pending) ||
        qatomic_read(&d->pgraph.sync_pending) ||
        qatomic_read(&d->pgraph.flush_pending)) {
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_mutex_lock(&d->pgraph.lock);
        NV2A_PG_OWNER(4);
        if (qatomic_read(&r->downloads_pending)) {
            pgraph_mtl_process_pending_downloads(d);
        }
        if (qatomic_read(&r->download_dirty_surfaces_pending)) {
            pgraph_mtl_download_dirty_surfaces(d);
        }
        if (qatomic_read(&d->pgraph.sync_pending)) {
            pgraph_mtl_sync(d);
        }
        if (qatomic_read(&d->pgraph.flush_pending)) {
            pgraph_mtl_flush(d);
        }
        NV2A_PG_RELEASE();
        qemu_mutex_unlock(&d->pgraph.lock);
        qemu_mutex_lock(&d->pfifo.lock);
    }
}

/*
 * Called from the UI thread, which on iOS is the main thread and also handles
 * touches. Presentation happens on the PFIFO thread; only ask for it, so that
 * touches are not held up while it runs. Returns 0 because there is no OpenGL
 * texture to hand back.
 */
static int pgraph_mtl_get_framebuffer_surface(NV2AState *d)
{
    qemu_mutex_lock(&d->pfifo.lock);
    if (!d->exiting && !qatomic_read(&d->pgraph.sync_pending)) {
        qatomic_set(&d->pgraph.sync_pending, true);
        pfifo_kick(d);
    }
    qemu_mutex_unlock(&d->pfifo.lock);
    return 0;
}

static void pgraph_mtl_clear_report_value(NV2AState *d)
{
}

static void pgraph_mtl_draw_begin(NV2AState *d)
{
}

static void pgraph_mtl_draw_end(NV2AState *d)
{
    d->pgraph.mtl_renderer_state->stats.draws++;
    pgraph_mtl_flush_draw(d);
}

static void pgraph_mtl_flip_stall(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    int64_t start = g_get_monotonic_time();
    pgraph_mtl_end_frame(d);
    r->unsubmitted_draws = 0;
    r->stats.flip_wait_us += g_get_monotonic_time() - start;

    pgraph_mtl_expire_surfaces(d);
    pgraph_mtl_expire_textures(d);

    r->guest_flips++;
    r->stats.flips++;
    pgraph_mtl_trace_flip(d);
}

static void pgraph_mtl_get_report(NV2AState *d, uint32_t parameter)
{
    pgraph_write_zpass_pixel_cnt_report(d, parameter, 0);
}

static void pgraph_mtl_blit(NV2AState *d)
{
    d->pgraph.mtl_renderer_state->stats.blits++;
    pgraph_mtl_image_blit(d);
}

static void pgraph_mtl_pre_savevm_trigger(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    qemu_event_reset(&r->dirty_surfaces_download_complete);
    qatomic_set(&r->download_dirty_surfaces_pending, true);
}

static void pgraph_mtl_pre_savevm_wait(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    qemu_event_wait(&r->dirty_surfaces_download_complete);
}

static void pgraph_mtl_pre_shutdown_trigger(NV2AState *d)
{
}

static void pgraph_mtl_pre_shutdown_wait(NV2AState *d)
{
}

static void pgraph_mtl_process_pending_reports(NV2AState *d)
{
}

static void pgraph_mtl_surface_update(NV2AState *d, bool upload,
                                      bool color_write, bool zeta_write)
{
    /* Targets are bound by each clear and draw. */
}

/* On failure PGRAPH falls back to the default renderer. */
static void pgraph_mtl_init(NV2AState *d, Error **errp)
{
    PGRAPHState *pg = &d->pgraph;
    pg->mtl_renderer_state = NULL;

    if (!xemu_ios_vulkan_presenter_enabled()) {
        error_setg(errp, "Metal renderer needs the CAMetalLayer presenter");
        return;
    }

    const char *error = NULL;
    MtlBackend *backend = mtl_backend_create(xemu_ios_get_metal_layer(),
                                             d->vram_ptr,
                                             memory_region_size(d->vram),
                                             &error);
    if (!backend) {
        error_setg(errp, "%s", error);
        return;
    }

    PGRAPHMtlState *r = g_new0(PGRAPHMtlState, 1);
    r->backend = backend;
    r->stats.start_us = g_get_monotonic_time();
    const char *frame_ahead = getenv("XEMU_IOS_METAL_FRAME_AHEAD");
    r->frame_ahead = frame_ahead && !strcmp(frame_ahead, "1") &&
                     mtl_backend_enable_frame_ahead(backend);
    fprintf(stderr, "xemu_ios: metal: cpu_wait=%s\n",
            r->frame_ahead ? "one_frame_ahead" : "every_frame");
    pg->mtl_renderer_state = r;
    /* No resolution scaling yet; the shader generators need the factor */
    pg->surface_scale_factor = 1;
    pgraph_mtl_init_surfaces(pg);
    pgraph_mtl_init_shaders(pg);
    pgraph_mtl_init_textures(pg);
    pgraph_mtl_init_draw(pg);
}

static void pgraph_mtl_finalize(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (!r) {
        return;
    }

    pgraph_mtl_finalize_textures(pg);
    pgraph_mtl_finalize_surfaces(pg);
    pgraph_mtl_finalize_draw(pg);
    pgraph_mtl_finalize_shaders(pg);
    mtl_image_destroy(r->vram_image);
    mtl_backend_destroy(r->backend);
    g_free(r);
    pg->mtl_renderer_state = NULL;
}

static PGRAPHRenderer pgraph_mtl_renderer = {
    .type = CONFIG_DISPLAY_RENDERER_METAL,
    .name = "Metal",
    .ops = {
        .init = pgraph_mtl_init,
        .finalize = pgraph_mtl_finalize,
        .clear_report_value = pgraph_mtl_clear_report_value,
        .clear_surface = pgraph_mtl_clear_surface,
        .draw_begin = pgraph_mtl_draw_begin,
        .draw_end = pgraph_mtl_draw_end,
        .flip_stall = pgraph_mtl_flip_stall,
        .flush_draw = pgraph_mtl_flush_draw,
        .get_report = pgraph_mtl_get_report,
        .image_blit = pgraph_mtl_blit,
        .pre_savevm_trigger = pgraph_mtl_pre_savevm_trigger,
        .pre_savevm_wait = pgraph_mtl_pre_savevm_wait,
        .pre_shutdown_trigger = pgraph_mtl_pre_shutdown_trigger,
        .pre_shutdown_wait = pgraph_mtl_pre_shutdown_wait,
        .process_pending = pgraph_mtl_process_pending,
        .process_pending_reports = pgraph_mtl_process_pending_reports,
        .surface_update = pgraph_mtl_surface_update,
        .get_framebuffer_surface = pgraph_mtl_get_framebuffer_surface,
    }
};

static void __attribute__((constructor)) register_renderer(void)
{
    pgraph_renderer_register(&pgraph_mtl_renderer);
}
