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
#include "qemu/xemu-ios-exec-stats.h"
#include "ui/xemu-ios-frame-lock.h"
#include "ui/xemu-ios-game-qos.h"
#include "ui/xemu-ios-hitch.h"
#include "ui/xemu-settings.h"
#include "ui/xemu-widescreen.h"
#include <math.h>

bool xemu_ios_metal_presenter_enabled(void);
void *xemu_ios_get_metal_layer(void);
void *xemu_ios_copy_external_metal_layer(void);
void xemu_ios_release_metal_layer(void *layer);
void xemu_ios_configure_presenter_metal_layer(void *metal_layer);
void xemu_ios_set_metal_renderer_presenting(bool presenting);

#define STATS_INTERVAL_US (5 * G_USEC_PER_SEC)
#define HUD_INTERVAL_US (G_USEC_PER_SEC / 2)
#define MAX_SURFACE_SCALE 4

/* For the app's stats overlay; must match DukeXDisplayStats in Swift */
typedef struct DukeXDisplayStats {
    uint64_t sample_id;
    double presenter_fps;
    double guest_fps;
    double frame_ms;
    double gpu_busy; /* Percent */
    double vertex_mib_per_s;
    int32_t draws_per_frame;
    int32_t surface_downloads_per_s;
    int32_t surface_uploads_per_s;
    int32_t surface_textures_per_s;
    int32_t texture_uploads_per_s;
    int32_t skipped_draws_per_s; /* Waiting for a shader being built */
    int32_t pipelines;
    int32_t shaders;
} DukeXDisplayStats;

static GMutex hud_lock;
static DukeXDisplayStats hud_stats;

int xemu_ios_copy_display_stats(DukeXDisplayStats *out_stats);

/* Called from the app's main thread */
int xemu_ios_copy_display_stats(DukeXDisplayStats *out_stats)
{
    g_mutex_lock(&hud_lock);
    bool valid = out_stats && hud_stats.sample_id;
    if (valid) {
        *out_stats = hud_stats;
    }
    g_mutex_unlock(&hud_lock);
    return valid;
}

/* Publishes what happened since the last call */
static void publish_hud_stats(PGRAPHMtlState *r, int64_t elapsed)
{
    const MtlStats *s = &r->stats, *b = &r->hud_base;
    double seconds = elapsed / (double)G_USEC_PER_SEC;
    unsigned int flips = s->flips - b->flips;
    double guest_fps = flips / seconds;

    g_mutex_lock(&hud_lock);
    hud_stats = (DukeXDisplayStats){
        .sample_id = hud_stats.sample_id + 1,
        .presenter_fps = (s->presents - b->presents) / seconds,
        .guest_fps = guest_fps,
        .frame_ms = flips ? 1000.0 / guest_fps : 0.0,
        .gpu_busy = (s->gpu_ns - b->gpu_ns) / (elapsed * 10.0),
        .vertex_mib_per_s = (s->vertex_bytes - b->vertex_bytes) /
                            (1024.0 * 1024.0) / seconds,
        .draws_per_frame = flips ? (s->draws - b->draws) / flips : 0,
        .surface_downloads_per_s = (s->downloads - b->downloads) / seconds,
        .surface_uploads_per_s = (s->uploads - b->uploads) / seconds,
        .surface_textures_per_s =
            (s->surface_textures - b->surface_textures) / seconds,
        .texture_uploads_per_s =
            (s->texture_uploads - b->texture_uploads) / seconds,
        .skipped_draws_per_s =
            (s->waiting_draws - b->waiting_draws) / seconds,
        .pipelines = g_hash_table_size(r->pipelines),
        .shaders = g_hash_table_size(r->programs),
    };
    g_mutex_unlock(&hud_lock);
}

static void pgraph_mtl_log_stats(PGRAPHMtlState *r)
{
    MtlStats *s = &r->stats;
    int64_t now = g_get_monotonic_time();
    int64_t elapsed = now - s->start_us;
    bool log_due = elapsed >= STATS_INTERVAL_US;

    if (log_due || now - r->hud_start_us >= HUD_INTERVAL_US) {
        s->gpu_ns += mtl_backend_take_gpu_ns(r->backend);
        /* Skip a first or very short window: its rates would be noise */
        if (r->hud_start_us && now - r->hud_start_us >= HUD_INTERVAL_US / 2) {
            publish_hud_stats(r, now - r->hud_start_us);
        }
        r->hud_base = *s;
        r->hud_start_us = now;
    }

    if (!log_due) {
        return;
    }
    /* Count the compiler thread's finished work in this window */
    pgraph_mtl_collect_compiled(r);

    double seconds = elapsed / (double)G_USEC_PER_SEC;
    unsigned int attempts = s->presents + s->failed_presents + s->skipped_presents;

    fprintf(stderr,
            "xemu_ios: metal: %.1fs presents=%.1f/s guest_flips=%.1f/s "
            "draws=%u clears=%u skipped_clears=%u blits=%u surfaces=%u "
            "failed_presents=%u frame_ahead=%d\n",
            seconds, s->presents / seconds, s->flips / seconds, s->draws,
            s->clears, s->skipped_clears, s->blits, r->num_surfaces,
            s->failed_presents, r->frame_ahead);
    unsigned int requests = qatomic_xchg(&r->present_requests, 0);
    unsigned int coalesced = qatomic_xchg(&r->present_coalesced, 0);
    fprintf(stderr,
            "xemu_ios: metal: pacing: requests=%.1f/s coalesced=%.1f/s "
            "acquire=%.0fms gpu_busy=%.1f%% "
            "gpu_per_flip=%.2fms\n",
            requests / seconds, coalesced / seconds, s->acquire_us / 1000.0,
            100.0 * s->gpu_ns / 1000.0 / elapsed,
            s->flips ? s->gpu_ns / 1e6 / s->flips : 0.0);
    MtlShownStats shown;
    mtl_backend_take_shown_stats(r->backend, &shown);
    unsigned int late_done, late_skipped;
    mtl_backend_take_late_stats(r->backend, &late_done, &late_skipped);
    if (r->late_present) {
        fprintf(stderr,
                "xemu_ios: metal: late present: presented=%.1f/s "
                "replaced_or_failed=%.1f/s controls_only=%.1f/s\n",
                late_done / seconds, late_skipped / seconds,
                s->skin_repeats / seconds);
    }
    fprintf(stderr,
            "xemu_ios: metal: on-screen: shown=%.1f/s dropped=%.1f/s "
            "gaps<12ms=%u 12-20=%u 20-28=%u 28-36=%u 36-60=%u 60+=%u "
            "max=%.0fms\n",
            shown.shown / seconds, shown.dropped / seconds, shown.gaps[0],
            shown.gaps[1], shown.gaps[2], shown.gaps[3], shown.gaps[4],
            shown.gaps[5], shown.max_gap_ms);
    xemu_ios_frame_lock_log();
    xemu_ios_game_qos_log();
    xemu_ios_hitch_log();
    mtl_backend_gpu_profile_report(r->backend, seconds);
    fprintf(stderr,
            "xemu_ios: metal: present_block=%.1f%% (avg %.2fms) "
            "uploads=%u/%.0fms downloads=%u/%.0fms flip_wait=%.0fms "
            "vram_presents=%u blank_presents=%u skipped_presents=%.1f/s "
            "video=%u video_refused=%u\n",
            100.0 * s->present_us / elapsed,
            attempts ? s->present_us / 1000.0 / attempts : 0.0,
            s->uploads, s->upload_us / 1000.0,
            s->downloads, s->download_us / 1000.0,
            s->flip_wait_us / 1000.0,
            s->vram_presents, s->blank_presents,
            s->skipped_presents / seconds, s->video_presents,
            s->video_refused);
    fprintf(stderr,
            "xemu_ios: metal: draw: drawn=%u no_target=%u no_shader=%u "
            "bad_vertices=%u cpu=%.1f%% vertex_data=%.1fMiB "
            "counted=%u reports=%u (immediate=%u reused=%u) report_clears=%u "
            "report_waits=%u "
            "polygon_offset=%u cylindrical_wrap=%u kept_depth=%u "
            "kept_color=%u "
            "submits=%u\n",
            s->drawn, s->no_target, s->no_shader, s->bad_vertices,
            100.0 * s->draw_us / elapsed,
            s->vertex_bytes / (1024.0 * 1024.0), s->counted_draws,
            s->reports, s->reports_immediate, s->reports_reused,
            s->report_clears,
            s->report_waits, s->offset_draws,
            s->wrap_draws, s->kept_depth_draws, s->kept_color_draws,
            mtl_backend_take_submits(r->backend));
    fprintf(stderr,
            "xemu_ios: metal: shaders: new_states=%u vsh=%u psh=%u "
            "failed=%u build=%.0fms pipelines=%u failed=%u "
            "pipeline_build=%.0fms | total states=%u pipelines=%u "
            "failed_shaders=%u failed_pipelines=%u | background: "
            "shaders=%u pipelines=%u skipped_draws=%u | cached: jobs=%u "
            "late=%u waited=%.0fms | waited for: %u\n",
            s->shader_states, s->vertex_shaders, s->fragment_shaders,
            s->failed_shaders, s->shader_us / 1000.0, s->pipelines,
            s->failed_pipelines, s->pipeline_us / 1000.0,
            g_hash_table_size(r->programs), g_hash_table_size(r->pipelines),
            r->total_failed_shaders, r->total_failed_pipelines,
            s->async_shaders, s->async_pipelines, s->waiting_draws,
            s->cached_jobs, s->cached_late, s->cached_wait_us / 1000.0,
            s->waited_builds);

    fprintf(stderr,
            "xemu_ios: metal: textures: uploads=%u/%.1fMiB/%.0fms cached=%u/"
            "%.0fMiB from_surface=%u copies=%u from_depth=%u "
            "depth_via_memory=%u "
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
            "incomplete_reads=%u downloads_read=%u swizzled_target_draws=%u "
            "queued_stores=%u store_waits=%u (cpu=%u texture=%u avoided=%u) "
            "layout_changes=%u (rescaled=%u) depth_writebacks=%u "
            "depth_saves_queued=%u depth_waits=%u "
            "gpu_waits=%u/%.0fms\n",
            s->evict_downloads, s->cpu_downloads, s->incomplete_reads,
            s->read_downloads, s->swizzled_targets, s->queued_stores,
            s->store_waits, s->cpu_store_waits, s->texture_store_waits,
            s->store_waits_avoided, s->layout_changes, s->rescaled_changes,
            s->depth_downloads, s->depth_saves_queued, s->depth_waits,
            s->gpu_waits, s->gpu_wait_us / 1000.0);

    fprintf(stderr,
            "xemu_ios: metal: shader_cache: hits=%u misses=%u "
            "translate=%.0fms compile=%.0fms direct=%u direct_failed=%u "
            "total_direct_failed=%u\n",
            s->cache_hits, s->cache_misses, s->translate_us / 1000.0,
            s->compile_us / 1000.0, s->direct_shaders, s->direct_failed,
            r->total_direct_failed);

    memset(s, 0, sizeof(*s));
    memset(&r->hud_base, 0, sizeof(r->hud_base));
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

/* As the Vulkan renderer: DS_DX/DT_DY are 12.20 fixed point */
static float pvideo_scale(unsigned int din_dout, unsigned int output_size)
{
    float in = din_dout * (output_size - 1.0f);
    in = floorf(in / (1 << 20) + 0.5f);
    return (in + 1.0f) / output_size;
}

/* Count a refused overlay, and log it now and then */
static void video_refuse(PGRAPHMtlState *r, const char *why, uint32_t a,
                         uint32_t b, uint32_t c)
{
    static unsigned int logged;

    r->stats.video_refused++;
    if (logged < 16 || !(logged % 600)) {
        fprintf(stderr, "xemu_ios: metal: video overlay not shown: %s "
                "(%u %u %u)\n", why, a, b, c);
    }
    logged++;
}

/*
 * The PVIDEO overlay (video playback: intros, cutscenes, menus), read from
 * its registers as the Vulkan renderer does (get_pvideo_state), with its
 * frame loaded from video memory. Returns false when there is none to draw.
 * @frame is the image being presented, for the color key's levels.
 */
static bool video_overlay(NV2AState *d, MtlImage *frame, MtlOverlay *out)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    const uint32_t *regs = d->pvideo.regs;

    /*
     * 0xFFFFFFFF in SIZE_IN is what games write while starting or stopping
     * the overlay; the Vulkan renderer treats it as stopped too.
     */
    if (!(regs[NV_PVIDEO_BUFFER] & NV_PVIDEO_BUFFER_0_USE) ||
        regs[NV_PVIDEO_SIZE_IN] == 0xFFFFFFFF || !frame) {
        return false;
    }

    uint32_t format = GET_MASK(regs[NV_PVIDEO_FORMAT], NV_PVIDEO_FORMAT_COLOR);
    if (format != NV_PVIDEO_FORMAT_COLOR_LE_CR8YB8CB8YA8) {
        video_refuse(r, "color format", format, 0, 0);
        return false;
    }

    hwaddr base = regs[NV_PVIDEO_BASE];
    hwaddr limit = regs[NV_PVIDEO_LIMIT];
    hwaddr offset = regs[NV_PVIDEO_OFFSET];
    unsigned int pitch = GET_MASK(regs[NV_PVIDEO_FORMAT],
                                  NV_PVIDEO_FORMAT_PITCH);
    unsigned int in_width = GET_MASK(regs[NV_PVIDEO_SIZE_IN],
                                     NV_PVIDEO_SIZE_IN_WIDTH);
    unsigned int in_height = GET_MASK(regs[NV_PVIDEO_SIZE_IN],
                                      NV_PVIDEO_SIZE_IN_HEIGHT);
    unsigned int out_width = GET_MASK(regs[NV_PVIDEO_SIZE_OUT],
                                      NV_PVIDEO_SIZE_OUT_WIDTH);
    unsigned int out_height = GET_MASK(regs[NV_PVIDEO_SIZE_OUT],
                                       NV_PVIDEO_SIZE_OUT_HEIGHT);
    if (!in_width || !in_height || !out_width || !out_height || !pitch) {
        video_refuse(r, "size", in_width, in_height, pitch);
        return false;
    }

    uint32_t ds_dx = regs[NV_PVIDEO_DS_DX];
    uint32_t dt_dy = regs[NV_PVIDEO_DT_DY];
    float scale_x = ds_dx == NV_PVIDEO_DIN_DOUT_UNITY ?
                        1.0f : pvideo_scale(ds_dx, out_width);
    float scale_y = dt_dy == NV_PVIDEO_DIN_DOUT_UNITY ?
                        1.0f : pvideo_scale(dt_dy, out_height);

    /* A larger input than output is cut to it on the hardware, not scaled */
    if (in_width > out_width) {
        in_width = floorf(out_width * scale_x + 0.5f);
    }
    if (in_height > out_height) {
        in_height = floorf(out_height * scale_y + 0.5f);
    }
    /* GBGR422 textures hold pixel pairs */
    in_width &= ~1u;
    if (!in_width || !in_height || in_width > 4096 || in_height > 4096) {
        video_refuse(r, "input size", in_width, in_height, 0);
        return false;
    }

    /* The whole frame inside its DMA object and video memory, blittable */
    uint64_t span = (uint64_t)pitch * in_height;
    if (pitch < in_width * 2 || offset > limit || span > limit - offset ||
        base + offset + span > memory_region_size(d->vram)) {
        video_refuse(r, "bounds", pitch, (uint32_t)offset, (uint32_t)limit);
        return false;
    }
    if ((base + offset) % 4 || pitch % 4) {
        video_refuse(r, "alignment", (uint32_t)(base + offset), pitch, 0);
        return false;
    }

    if (!r->video_image || r->video_width != in_width ||
        r->video_height != in_height) {
        mtl_image_destroy(r->video_image);
        r->video_image = mtl_image_create(r->backend, MTL_IMAGE_YUY2,
                                          in_width, in_height);
        r->video_width = in_width;
        r->video_height = in_height;
        if (!r->video_image) {
            video_refuse(r, "texture", in_width, in_height, 0);
            return false;
        }
    }
    /* Every present: decoders write their frames with the CPU */
    mtl_image_load(r->backend, r->video_image, base + offset, pitch);

    uint32_t key = regs[NV_PVIDEO_COLOR_KEY];
    MtlImageFormat frame_format = mtl_image_format(frame);
    *out = (MtlOverlay){
        .video = r->video_image,
        .in_pos = { GET_MASK(regs[NV_PVIDEO_POINT_IN], NV_PVIDEO_POINT_IN_S) /
                        16.0f,
                    GET_MASK(regs[NV_PVIDEO_POINT_IN], NV_PVIDEO_POINT_IN_T) /
                        8.0f },
        .out_pos = { GET_MASK(regs[NV_PVIDEO_POINT_OUT],
                              NV_PVIDEO_POINT_OUT_X),
                     GET_MASK(regs[NV_PVIDEO_POINT_OUT],
                              NV_PVIDEO_POINT_OUT_Y) },
        .out_size = { out_width, out_height },
        .scale = { scale_x, scale_y },
        .color_key = GET_MASK(regs[NV_PVIDEO_FORMAT],
                              NV_PVIDEO_FORMAT_DISPLAY),
        /* Color keying ignores alpha */
        .key = { GET_MASK(key, NV_PVIDEO_COLOR_KEY_RED),
                 GET_MASK(key, NV_PVIDEO_COLOR_KEY_GREEN),
                 GET_MASK(key, NV_PVIDEO_COLOR_KEY_BLUE) },
        .key_levels = { 255, 255, 255 },
    };
    if (frame_format == MTL_IMAGE_B5G6R5) {
        out->key_levels[0] = out->key_levels[2] = 31;
        out->key_levels[1] = 63;
    } else if (frame_format == MTL_IMAGE_BGR5A1) {
        out->key_levels[0] = out->key_levels[1] = out->key_levels[2] = 31;
    }
    r->stats.video_presents++;
    return true;
}

/* The shape to show the frame at (xemu's aspect ratio and fit), 0 to stretch */
static float display_aspect(unsigned int width, unsigned int height)
{
    return xemu_ios_display_aspect(width, height);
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
/*
 * Where in the drawable the game goes, as fractions of its size (the app's
 * touch skin screen area); all 0 for the whole drawable.
 */
static void display_region(double region[4])
{
    if (!xemu_ios_display_region(1.0, 1.0, &region[0], &region[1],
                                 &region[2], &region[3])) {
        region[0] = region[1] = region[2] = region[3] = 0.0;
    }
}

/*
 * Copy the app's on-screen controls (artwork and button states) to the
 * backend, which draws them over the frame. Artwork is uploaded again only
 * when the app changed it. Returns whether any are shown.
 */
static bool sync_skin(PGRAPHMtlState *r)
{
    bool enabled;
    uint64_t gen;
    const XemuSkinLayer *layers = xemu_ios_skin_lock(&enabled, &gen);
    MtlSkinQuad quads[XEMU_SKIN_MAX_LAYERS];
    unsigned int n = 0;

    if (gen != r->skin_image_gen) {
        for (int i = 0; i < XEMU_SKIN_MAX_LAYERS && i < MTL_SKIN_MAX_QUADS;
             i++) {
            const XemuSkinLayer *l = &layers[i];
            mtl_backend_skin_upload(r->backend, i, l->used ? l->pixels : NULL,
                                    l->width, l->height, l->stride);
        }
        r->skin_image_gen = gen;
    }
    for (int i = 0; enabled && i < XEMU_SKIN_MAX_LAYERS &&
                    i < MTL_SKIN_MAX_QUADS; i++) {
        const XemuSkinLayer *l = &layers[i];
        if (!l->used || l->alpha <= 0.0f) {
            continue;
        }
        float w = l->w * l->scale, h = l->h * l->scale;
        quads[n++] = (MtlSkinQuad){
            .x = l->x + (l->w - w) * 0.5f + l->tx,
            .y = l->y + (l->h - h) * 0.5f + l->ty,
            .w = w,
            .h = h,
            .alpha = l->alpha,
            .texture = (unsigned int)i,
        };
    }
    xemu_ios_skin_unlock();

    mtl_backend_set_skin_quads(r->backend, quads, n);
    bool changed = n != r->skin_quad_count ||
                   memcmp(quads, r->skin_quads, n * sizeof(quads[0]));
    if (changed) {
        memcpy(r->skin_quads, quads, n * sizeof(quads[0]));
        r->skin_quad_count = n;
        r->skin_dirty = true;
    }
    return n > 0;
}

/* Longer than a frame at 60 fps, much shorter than one at 30 */
#define FLIP_PRESENT_US 20000
/* A game at 30 or 20 fps shows its next frame, with new controls, by then */
#define CONTROLS_WAIT_US 60000

static bool present_would_repeat(NV2AState *d, PGRAPHMtlState *r)
{
    VGADisplayParams params;
    hwaddr addr;
    double dw, dh;

    if (!present_on_change() || !r->last_present.valid) {
        return false;
    }
    /* Video frames change without the frame under them changing */
    if ((d->pvideo.regs[NV_PVIDEO_BUFFER] & NV_PVIDEO_BUFFER_0_USE) &&
        d->pvideo.regs[NV_PVIDEO_SIZE_IN] != 0xFFFFFFFF) {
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
    double region[4];
    display_region(region);
    return surface == r->last_present.surface &&
           !memcmp(region, r->last_present.region, sizeof(region)) &&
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

    /*
     * Flips are presented as they come. What the UI thread asks for in between
     * (new controls, video) must not take the next frame's place on screen.
     */
    bool flipped = qatomic_xchg(&r->flip_request, false);
    if (!flipped && start - r->flip_present_us < FLIP_PRESENT_US) {
        r->stats.skipped_presents++;
        pgraph_mtl_log_stats(r);
        return;
    }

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

    sync_skin(r);
    bool skin_changed = r->skin_dirty;
    bool repeat = (!skin_changed || (r->skin_repeat && r->late_present)) &&
                  present_would_repeat(d, r);
    /*
     * The next frame draws the new controls. Showing this one again for them
     * (15 times a second in log 95104b48) takes GPU time and a drawable from
     * it.
     */
    if (repeat && skin_changed && !flipped && xemu_ios_frame_lock_waits() &&
        start - r->flip_present_us < CONTROLS_WAIT_US) {
        r->stats.skipped_presents++;
        pgraph_mtl_log_stats(r);
        return;
    }
    r->skin_dirty = false;
    /* Only the controls changed: show the same copy of the frame again */
    if (repeat && skin_changed) {
        repeat = r->last_present.late &&
                 mtl_backend_present_late_again(r->backend);
    }
    if (repeat) {
        if (skin_changed) {
            r->stats.presents++;
            r->stats.skin_repeats++;
        } else {
            r->stats.skipped_presents++;
        }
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
     * Late present (default): no drawable is taken here at all; the frame
     * is copied on the GPU and presented from another thread once that is
     * done. Video overlay frames use the direct path below.
     */
    bool video_maybe = (d->pvideo.regs[NV_PVIDEO_BUFFER] &
                        NV_PVIDEO_BUFFER_0_USE) &&
                       d->pvideo.regs[NV_PVIDEO_SIZE_IN] != 0xFFFFFFFF;
    bool late = r->late_present && !video_maybe;

    /*
     * Waiting for a free drawable can take most of a display refresh. The
     * guest CPU reads and writes PGRAPH registers (its vblank interrupt
     * handler does, 60 times a second), so do not hold pg->lock meanwhile.
     * Only this (PFIFO) thread uses the Metal backend and frees surfaces, so
     * nothing it relies on changes while the lock is dropped.
     */
    void *drawable = NULL;
    if (!late) {
        if (unlock) {
            NV2A_PG_RELEASE();
            qemu_mutex_unlock(&pg->lock);
        }
        int64_t acquire_start = g_get_monotonic_time();
        drawable = mtl_backend_acquire_drawable(r->backend);
        r->stats.acquire_us += g_get_monotonic_time() - acquire_start;
        if (unlock) {
            qemu_mutex_lock(&pg->lock);
            NV2A_PG_OWNER(3);
        }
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
    double region[4];
    display_region(region);
    MtlOverlay overlay;
    bool with_video = video_overlay(d, image, &overlay);
    bool presented;
    if (late) {
        presented = mtl_backend_present_late(r->backend, image, aspect,
                                             region[2] > 0.0 ? region : NULL,
                                             &wait_for_gpu);
    } else {
        presented = mtl_backend_present_drawable(
            r->backend, drawable, image, aspect,
            region[2] > 0.0 ? region : NULL, with_video ? &overlay : NULL,
            &wait_for_gpu);
    }
    if (presented) {
        r->stats.presents++;
        r->stats.vram_presents += from_vram;
        r->stats.blank_presents += image == NULL;

        /* Remember a target's image; memory and blank images always present. */
        r->last_present.valid = !from_vram && image != NULL;
        r->last_present.late = late;
        r->last_present.surface = surface;
        r->last_present.write_seq = surface ? surface->write_seq : 0;
        r->last_present.addr = d->pcrtc.start + params.line_offset;
        r->last_present.width = width;
        r->last_present.height = height;
        r->last_present.aspect = aspect;
        memcpy(r->last_present.region, region, sizeof(region));
        mtl_backend_layer_drawable_size(r->backend,
                                        &r->last_present.drawable_width,
                                        &r->last_present.drawable_height);
        r->last_present.time_us = g_get_monotonic_time();
        if (flipped) {
            r->flip_present_us = start;
        }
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

static void resolve_reports(NV2AState *d);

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
            /* A snapshot must not miss queued reports */
            resolve_reports(d);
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
 * The guest shows another buffer (from its CPU thread, in its vblank handler).
 * Present it right away: the UI thread asks 59.6 times a second, so it noticed
 * a flip after 0 to 17 ms, slowly going round, and frames were late or early
 * whenever that came close to a refresh of the screen.
 */
void pgraph_mtl_guest_flipped(NV2AState *d);
void pgraph_mtl_guest_flipped(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!r) {
        return;
    }
    xemu_ios_frame_lock_flip();
    xemu_ios_game_qos_flip();
    if (!r->frame_ahead || !xemu_ios_frame_lock_enabled()) {
        return;
    }
    qemu_mutex_lock(&d->pfifo.lock);
    if (!d->exiting) {
        qatomic_set(&r->flip_request, true);
        qatomic_set(&d->pgraph.sync_pending, true);
        pfifo_kick(d);
    }
    qemu_mutex_unlock(&d->pfifo.lock);
}

/*
 * Called from the UI thread, which on iOS is the main thread and also handles
 * touches. Presentation happens on the PFIFO thread; only ask for it, so that
 * touches are not held up while it runs. Returns 0 because there is no OpenGL
 * texture to hand back.
 */
static int pgraph_mtl_get_framebuffer_surface(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    qemu_mutex_lock(&d->pfifo.lock);
    if (r) {
        qatomic_inc(&r->present_requests);
    }
    if (!d->exiting && !qatomic_read(&d->pgraph.sync_pending)) {
        qatomic_set(&d->pgraph.sync_pending, true);
        pfifo_kick(d);
    } else if (r) {
        qatomic_inc(&r->present_coalesced);
    }
    qemu_mutex_unlock(&d->pfifo.lock);
    return 0;
}

/* Take the query results the GPU is known to have written */
static void collect_query_results(PGRAPHMtlState *r)
{
    unsigned int n = mtl_query_read(r->backend, r->query_segments_buf,
                                    r->query_counts_buf);

    for (unsigned int i = 0; i < n; i++) {
        uint64_t count = r->query_counts_buf[i];
        /* Reports divide by the scale: bring guest-size counts up to it */
        if (r->query_segments_buf[i] & 1) {
            count = count * r->half_scale * r->half_scale / 4;
        }
        if (r->reports->len) {
            MtlQueryResult result = { r->query_segments_buf[i], count };
            g_array_append_val(r->query_results, result);
        } else {
            /* Every later report covers these */
            r->zpass_count += count;
        }
    }
}

void pgraph_mtl_query_reserve(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!mtl_query_free(r->backend)) {
        pgraph_mtl_wait(d);
        collect_query_results(r);
    }
}

/* No counting draw is waiting for its result on the GPU */
static bool queries_idle(PGRAPHMtlState *r)
{
    return mtl_query_free(r->backend) == MTL_MAX_QUERIES;
}

#ifdef CONFIG_IOS
extern int xemu_ios_guest_wait_state; /* hw/xbox/nv2a/pfifo.c */
extern unsigned int xemu_ios_guest_wait_answers;
void xemu_ios_spin_wake(void);        /* target/i386/tcg/misc_helper.c */
#endif

static MtlPastReport *find_past_report(PGRAPHMtlState *r, uint32_t parameter)
{
    for (int i = 0; i < MTL_PAST_REPORTS; i++) {
        if (r->past_reports[i].valid &&
            r->past_reports[i].parameter == parameter) {
            return &r->past_reports[i];
        }
    }
    return NULL;
}

static void note_past_report(PGRAPHMtlState *r, const MtlReport *report,
                             uint32_t value)
{
    MtlPastReport *past = find_past_report(r, report->parameter);

    if (!past) {
        past = &r->past_reports[r->next_past_report++ % MTL_PAST_REPORTS];
    }
    *past = (MtlPastReport){ report->parameter, value, report->flip, true };
}

/*
 * Whether every report the guest has not got yet can be answered with its
 * result from a frame or so ago. Only for games that ask for one or two a
 * frame: those that ask for hundreds decide with them what to draw.
 */
static bool can_reuse_reports(PGRAPHMtlState *r)
{
    unsigned int open = 0;

    if (!r->reuse_reports || r->frame_reports > MTL_PAST_REPORTS ||
        r->last_frame_reports > MTL_PAST_REPORTS) {
        return false;
    }
    for (guint i = 0; i < r->reports->len; i++) {
        const MtlReport *report = &g_array_index(r->reports, MtlReport, i);
        if (report->clear || report->answered) {
            continue;
        }
        const MtlPastReport *past = find_past_report(r, report->parameter);
        if (!past || r->guest_flips - past->flip > 4) {
            return false;
        }
        open++;
    }
    return open > 0;
}

/*
 * Answer them. The real results are still counted when the GPU has them, for
 * the next time, but no longer written: the guest may have asked again.
 */
static void reuse_reports(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    for (guint i = 0; i < r->reports->len; i++) {
        MtlReport *report = &g_array_index(r->reports, MtlReport, i);
        if (!report->clear && !report->answered) {
            pgraph_write_zpass_pixel_cnt_report(
                d, report->parameter,
                find_past_report(r, report->parameter)->value);
            report->answered = true;
            r->stats.reports_reused++;
        }
    }
}

/*
 * Write the queued reports whose draws the GPU has finished, in order, as the
 * hardware would: the samples counted since the last clear by the draws before
 * the report. Does not wait. Needs pgraph.lock.
 */
static void deliver_reports(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!r->reports->len) {
        return;
    }
    collect_query_results(r);

    /* Every slot of an earlier segment has been read */
    uint32_t unread = mtl_query_unread_segment(r->backend);
    const MtlQueryResult *results =
        &g_array_index(r->query_results, MtlQueryResult, 0);
    guint pos = 0, i;
    bool wrote = false;
    for (i = 0; i < r->reports->len; i++) {
        const MtlReport *report = &g_array_index(r->reports, MtlReport, i);
        if (report->segment_end > unread) {
            break;
        }
        while (pos < r->query_results->len &&
               results[pos].segment < report->segment_end) {
            r->zpass_count += results[pos++].count;
        }
        if (report->clear) {
            r->zpass_count = 0;
        } else {
            /* The guest counts its own pixels, not the scaled ones */
            unsigned int num = d->pgraph.surface_scale_factor;
            unsigned int den = d->pgraph.surface_scale_halved ? 2 : 1;
            uint32_t value =
                MIN(r->zpass_count * (den * den) / (num * num), UINT32_MAX);
            if (!report->answered) {
                pgraph_write_zpass_pixel_cnt_report(d, report->parameter,
                                                    value);
                wrote = true;
            }
            note_past_report(r, report, value);
        }
    }
#ifdef CONFIG_IOS
    if (wrote) {
        /* A guest waiting for it in a loop may be asleep */
        qatomic_set(&xemu_ios_guest_wait_state, 0);
        xemu_ios_spin_wake();
    }
#endif
    if (i) {
        g_array_remove_range(r->reports, 0, i);
    }
    if (!r->reports->len) {
        /* Every later report covers these */
        while (pos < r->query_results->len) {
            r->zpass_count += results[pos++].count;
        }
    }
    if (pos) {
        g_array_remove_range(r->query_results, 0, pos);
    }
}

/*
 * Write every queued report now. Waits for the GPU, unless no counting draw is
 * in flight. Needs pgraph.lock.
 */
static void resolve_reports(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!r->reports->len) {
        return;
    }
    collect_query_results(r);
    if (!queries_idle(r)) {
        pgraph_mtl_wait(d);
        r->stats.report_waits++;
    }
    deliver_reports(d);
}

/* The GPU finished counting draws: have the PFIFO thread write their reports */
static void reports_ready(void *opaque)
{
    NV2AState *d = opaque;

    qemu_mutex_lock(&d->pfifo.lock);
    pfifo_kick(d);
    qemu_mutex_unlock(&d->pfifo.lock);
}

static void queue_report(PGRAPHMtlState *r, bool clear, uint32_t parameter)
{
    MtlReport report = { clear, parameter, r->next_query_segment,
                         r->guest_flips, false };

    g_array_append_val(r->reports, report);
    /* Later draws count toward later reports */
    r->new_query_needed = true;
}

static void pgraph_mtl_clear_report_value(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    r->stats.report_clears++;
    if (r->queries) {
        queue_report(r, true, 0);
        /* Nothing to count: done now (see pgraph_mtl_get_report) */
        if (queries_idle(r)) {
            resolve_reports(d);
        }
    }
}

static void pgraph_mtl_draw_begin(NV2AState *d)
{
}

static void pgraph_mtl_draw_end(NV2AState *d)
{
    d->pgraph.mtl_renderer_state->stats.draws++;
#ifdef CONFIG_IOS
    qatomic_set(&xemu_ios_guest_draws, xemu_ios_guest_draws + 1);
#endif
    pgraph_mtl_flush_draw(d);
    /* Registers a vertex program leaves for the next one (upstream aa54c34cae) */
    pgraph_vsh_carryover_update(&d->pgraph);
}

static void pgraph_mtl_flip_stall(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    int64_t start = g_get_monotonic_time();
    pgraph_mtl_end_frame(d);
    r->stats.flip_wait_us += g_get_monotonic_time() - start;

    if (r->async_reports) {
        /* Waiting here would undo frame ahead */
        deliver_reports(d);
    } else {
        /* Without frame ahead the GPU is idle now, so this costs nothing */
        resolve_reports(d);
    }

    pgraph_mtl_expire_surfaces(d);
    pgraph_mtl_expire_textures(d);

    r->last_frame_reports = r->frame_reports;
    r->frame_reports = 0;
    r->guest_flips++;
    r->stats.flips++;
#ifdef CONFIG_IOS
    qatomic_inc(&xemu_ios_guest_flips);
#endif
    pgraph_mtl_trace_flip(d);
#ifdef CONFIG_IOS
    xemu_ios_game_qos_ready();
#endif
}

static void pgraph_mtl_get_report(NV2AState *d, uint32_t parameter)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    r->stats.reports++;
    if (!r->queries) {
        pgraph_write_zpass_pixel_cnt_report(d, parameter, 0);
        return;
    }
    r->frame_reports++;
#ifdef CONFIG_IOS
    /* What was seen of the guest so far says nothing about this report */
    qatomic_set(&xemu_ios_guest_wait_state, 0);
#endif
    queue_report(r, false, parameter);
    /*
     * With no counting draw in flight the value is already known, so write
     * it as the hardware would on reaching this method. Morrowind polls
     * GetVisibilityTestResult in a loop after each report with no counted
     * draws at all; waiting for the FIFO to drain and the GPU to finish cost
     * it ~30% of the vCPU thread (log 15b9caac).
     */
    if (queries_idle(r)) {
        r->stats.reports_immediate++;
        resolve_reports(d);
    }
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

/*
 * From the PFIFO thread's loop, holding pfifo.lock: once the guest has sent
 * everything, write the reports it may be waiting for. With async reports,
 * only hand their draws to the GPU then, and write each when it has finished
 * (reports_ready brings the thread back here).
 *
 * Morrowind asks once a frame whether something is visible (probably the sun,
 * for its glare) and waits for the answer in a loop. When there is something
 * to count, the CPU and the GPU then took turns: 31-40 fps with both about
 * half idle (log 14c83b15). So when the guest has sent everything and still
 * only waits, it gets the last result (reuse_reports).
 */
static void pgraph_mtl_process_pending_reports(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    uint32_t *dma_get = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET];
    uint32_t *dma_put = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT];

    /* Only this thread queues reports and uses the backend */
    if (!r || !r->reports->len) {
        return;
    }
    bool drained = *dma_get == *dma_put;
    bool submit = false, reuse = false;
    if (r->async_reports) {
#ifdef CONFIG_IOS
        if (drained && can_reuse_reports(r)) {
            /* Have the CPU thread come back here once the guest waits */
            reuse = qatomic_cmpxchg(&xemu_ios_guest_wait_state, 0, 1) == 2;
        }
#endif
        const MtlReport *first = &g_array_index(r->reports, MtlReport, 0);
        const MtlReport *last =
            &g_array_index(r->reports, MtlReport, r->reports->len - 1);
        submit = drained && mtl_query_unsubmitted_segment(r->backend) <
                                last->segment_end;
        if (!submit && !reuse &&
            mtl_query_unfinished_segment(r->backend) < first->segment_end) {
            return;
        }
    } else if (!drained) {
        return;
    }
    qemu_mutex_unlock(&d->pfifo.lock);
    qemu_mutex_lock(&d->pgraph.lock);
    NV2A_PG_OWNER(4);
    if (r->async_reports) {
        if (submit) {
            mtl_backend_flush(r->backend);
        }
        deliver_reports(d);
        if (reuse && can_reuse_reports(r)) {
            reuse_reports(d);
#ifdef CONFIG_IOS
            /* After the reports: a loop that still waits did not need them */
            qatomic_store_release(&xemu_ios_guest_wait_answers,
                                  xemu_ios_guest_wait_answers + 1);
            qatomic_set(&xemu_ios_guest_wait_state, 0);
            xemu_ios_spin_wake();
#endif
        }
    } else {
        resolve_reports(d);
    }
    NV2A_PG_RELEASE();
    qemu_mutex_unlock(&d->pgraph.lock);
    qemu_mutex_lock(&d->pfifo.lock);
}

/* From a method, holding pgraph.lock: before the report DMA object changes */
static void pgraph_mtl_flush_reports(NV2AState *d)
{
    resolve_reports(d);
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

    if (!xemu_ios_metal_presenter_enabled()) {
        error_setg(errp, "Metal renderer needs the CAMetalLayer presenter");
        return;
    }

    const char *error = NULL;
    xemu_ios_set_metal_renderer_presenting(true);
    MtlBackend *backend = mtl_backend_create(xemu_ios_get_metal_layer(),
                                             d->vram_ptr,
                                             memory_region_size(d->vram),
                                             &error);
    if (!backend) {
        xemu_ios_set_metal_renderer_presenting(false);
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
    r->reports = g_array_new(false, false, sizeof(MtlReport));
    r->query_results = g_array_new(false, false, sizeof(MtlQueryResult));
    r->query_segments_buf = g_new(uint32_t, MTL_MAX_QUERIES);
    r->query_counts_buf = g_new(uint64_t, MTL_MAX_QUERIES);
    r->next_query_segment = 2;
    const char *queries = getenv("XEMU_IOS_METAL_QUERIES");
    r->queries = !queries || strcmp(queries, "0");
    const char *async_reports = getenv("XEMU_IOS_METAL_ASYNC_REPORTS");
    r->async_reports = r->frame_ahead && r->queries &&
                       (!async_reports || strcmp(async_reports, "0"));
    if (r->async_reports) {
        mtl_backend_set_query_callback(backend, reports_ready, d);
    }
    fprintf(stderr, "xemu_ios: metal: occlusion reports: %s\n",
            r->async_reports ? "async" : "wait");
    const char *reuse = getenv("XEMU_IOS_METAL_REUSE_REPORTS");
    r->reuse_reports = r->async_reports && (!reuse || strcmp(reuse, "0"));
    fprintf(stderr, "xemu_ios: metal: waiting for occlusion reports: %s\n",
            r->reuse_reports ? "answered with the last result" : "wait");
    const char *depth_writeback = getenv("XEMU_IOS_DEPTH_WRITEBACK");
    r->depth_writeback = !depth_writeback || strcmp(depth_writeback, "0");
    const char *rescale = getenv("XEMU_IOS_METAL_RESCALE_LAYOUTS");
    r->rescale_layouts = !rescale || strcmp(rescale, "0");
    fprintf(stderr, "xemu_ios: metal: layout changes across scales: %s\n",
            r->rescale_layouts ? "in place" : "through memory");
    const char *keep_depth = getenv("XEMU_IOS_METAL_KEEP_DEPTH");
    r->keep_pass_depth = !keep_depth || strcmp(keep_depth, "0");
    const char *keep_color = getenv("XEMU_IOS_METAL_KEEP_COLOR");
    r->keep_pass_color = !keep_color || strcmp(keep_color, "0");
    /*
     * Off by default: one big pass per frame made Hunter run hotter (log
     * bbd3db69), probably because the GPU then works in one late burst.
     */
    const char *defer = getenv("XEMU_IOS_METAL_DEFER_SUBMIT");
    bool defer_submit = defer && !strcmp(defer, "1");
    mtl_backend_set_submit(backend, 256, defer_submit);
    const char *late_present = getenv("XEMU_IOS_METAL_LATE_PRESENT");
    r->late_present = !late_present || strcmp(late_present, "0");
    fprintf(stderr, "xemu_ios: metal: late present: %s\n",
            r->late_present ? "on (drawable taken after the frame's GPU work)"
                            : "off");
    const char *skin_repeat = getenv("XEMU_IOS_METAL_SKIN_REPEAT");
    r->skin_repeat = !skin_repeat || strcmp(skin_repeat, "0");
    fprintf(stderr, "xemu_ios: metal: controls-only presents: %s\n",
            r->skin_repeat ? "reuse the frame copy" : "copy the frame again");
    const char *fold = getenv("XEMU_IOS_METAL_FOLD_CLEARS");
    bool fold_clears = !fold || strcmp(fold, "0");
    mtl_backend_set_fold_clears(backend, fold_clears);
    fprintf(stderr, "xemu_ios: metal: passes: keep_depth=%d keep_color=%d "
            "defer_submit=%d fold_clears=%d\n", r->keep_pass_depth,
            r->keep_pass_color, defer_submit, fold_clears);
    pg->mtl_renderer_state = r;
    /* Fixed for the session: every render target is made at this scale */
    const char *scale_env = getenv("XEMU_IOS_METAL_SCALE");
    double scale = scale_env ? g_ascii_strtod(scale_env, NULL) :
                               g_config.display.quality.surface_scale;
    /* In half steps: 1.5x doubles as factor 3, halved */
    unsigned int halves =
        lrint(MIN(MAX(scale, 1.0), (double)MAX_SURFACE_SCALE) * 2);
    pg->surface_scale_halved = halves & 1;
    pg->surface_scale_factor = halves & 1 ? halves : halves / 2;
    mtl_backend_set_scale(backend, halves);
    r->half_scale = MAX(halves, 2);
    fprintf(stderr, "xemu_ios: metal: resolution scale %gx\n",
            pgraph_surface_scale(pg));
    const char *fxaa_env = getenv("XEMU_IOS_METAL_FXAA");
    bool fxaa = fxaa_env && !strcmp(fxaa_env, "1");
    mtl_backend_set_fxaa(backend, fxaa);
    fprintf(stderr, "xemu_ios: metal: fxaa: %s\n", fxaa ? "on" : "off");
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
    mtl_image_destroy(r->video_image);
    mtl_backend_destroy(r->backend);
    g_array_free(r->reports, true);
    g_array_free(r->query_results, true);
    g_free(r->query_segments_buf);
    g_free(r->query_counts_buf);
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
        .flush_reports = pgraph_mtl_flush_reports,
        .surface_update = pgraph_mtl_surface_update,
        .get_framebuffer_surface = pgraph_mtl_get_framebuffer_surface,
    }
};

static void __attribute__((constructor)) register_renderer(void)
{
    pgraph_renderer_register(&pgraph_mtl_renderer);
}
