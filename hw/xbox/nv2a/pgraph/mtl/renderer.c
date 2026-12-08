/*
 * Geforce NV2A PGRAPH Metal Renderer
 *
 * Phase 1 of the native Metal backend: it consumes guest GPU work without
 * drawing it and shows a solid color, to prove that the renderer can start
 * and reach the screen. The color pulses as the guest finishes frames.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "hw/hw.h"
#include "hw/xbox/nv2a/nv2a_int.h"
#include "presenter.h"

bool xemu_ios_vulkan_presenter_enabled(void);
void *xemu_ios_get_metal_layer(void);

#define STATS_INTERVAL_US (5 * G_USEC_PER_SEC)
#define PULSE_PERIOD_FLIPS 120

/* All fields are only touched from the PFIFO thread. */
struct PGRAPHMtlState {
    MtlPresenter *presenter;
    uint64_t guest_flips;

    /* Counts since the last statistics line. */
    int64_t stats_start_us;
    unsigned presents;
    unsigned failed_presents;
    unsigned flips;
    unsigned draws;
    unsigned clears;
};

static void pgraph_mtl_log_stats(PGRAPHMtlState *r)
{
    int64_t now = g_get_monotonic_time();
    int64_t elapsed = now - r->stats_start_us;

    if (elapsed < STATS_INTERVAL_US) {
        return;
    }

    double seconds = elapsed / (double)G_USEC_PER_SEC;
    fprintf(stderr,
            "xemu_ios: metal: %.1fs presents=%.1f/s guest_flips=%.1f/s "
            "draws=%u clears=%u failed_presents=%u\n",
            seconds, r->presents / seconds, r->flips / seconds,
            r->draws, r->clears, r->failed_presents);

    r->stats_start_us = now;
    r->presents = r->failed_presents = r->flips = r->draws = r->clears = 0;
}

static void pgraph_mtl_present(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    /* Triangle wave from 0.4 to 1.0 and back, driven by guest frames. */
    unsigned step = r->guest_flips % PULSE_PERIOD_FLIPS;
    unsigned half = PULSE_PERIOD_FLIPS / 2;
    double level = 0.4 + 0.6 * (step < half ? step : PULSE_PERIOD_FLIPS - step)
                             / (double)half;

    if (mtl_presenter_clear(r->presenter, 0.35 * level, 0.05, 0.6 * level)) {
        r->presents++;
    } else {
        r->failed_presents++;
    }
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
    qatomic_set(&d->pgraph.flush_pending, false);
    qemu_event_set(&d->pgraph.flush_complete);
}

static void pgraph_mtl_process_pending(NV2AState *d)
{
    if (qatomic_read(&d->pgraph.sync_pending) ||
        qatomic_read(&d->pgraph.flush_pending)) {
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_mutex_lock(&d->pgraph.lock);
        if (qatomic_read(&d->pgraph.sync_pending)) {
            pgraph_mtl_sync(d);
        }
        if (qatomic_read(&d->pgraph.flush_pending)) {
            pgraph_mtl_flush(d);
        }
        qemu_mutex_unlock(&d->pgraph.lock);
        qemu_mutex_lock(&d->pfifo.lock);
    }
}

/*
 * Called from the UI thread. Presentation happens on the PFIFO thread, as it
 * does for Vulkan. Returns 0 because there is no OpenGL texture to hand back.
 */
static int pgraph_mtl_get_framebuffer_surface(NV2AState *d)
{
    qemu_mutex_lock(&d->pfifo.lock);
    if (d->exiting) {
        /* The PFIFO thread may be gone, and nothing would wake us. */
        qemu_mutex_unlock(&d->pfifo.lock);
        return 0;
    }
    qemu_event_reset(&d->pgraph.sync_complete);
    qatomic_set(&d->pgraph.sync_pending, true);
    pfifo_kick(d);
    qemu_mutex_unlock(&d->pfifo.lock);
    qemu_event_wait(&d->pgraph.sync_complete);
    return 0;
}

static void pgraph_mtl_clear_report_value(NV2AState *d)
{
}

static void pgraph_mtl_clear_surface(NV2AState *d, uint32_t parameter)
{
    d->pgraph.mtl_renderer_state->clears++;
}

static void pgraph_mtl_draw_begin(NV2AState *d)
{
}

static void pgraph_mtl_draw_end(NV2AState *d)
{
    d->pgraph.mtl_renderer_state->draws++;
}

static void pgraph_mtl_flip_stall(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    r->guest_flips++;
    r->flips++;
}

static void pgraph_mtl_flush_draw(NV2AState *d)
{
}

static void pgraph_mtl_get_report(NV2AState *d, uint32_t parameter)
{
    pgraph_write_zpass_pixel_cnt_report(d, parameter, 0);
}

static void pgraph_mtl_image_blit(NV2AState *d)
{
}

static void pgraph_mtl_pre_savevm_trigger(NV2AState *d)
{
}

static void pgraph_mtl_pre_savevm_wait(NV2AState *d)
{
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
    MtlPresenter *presenter =
        mtl_presenter_create(xemu_ios_get_metal_layer(), &error);
    if (!presenter) {
        error_setg(errp, "%s", error);
        return;
    }

    PGRAPHMtlState *r = g_new0(PGRAPHMtlState, 1);
    r->presenter = presenter;
    r->stats_start_us = g_get_monotonic_time();
    pg->mtl_renderer_state = r;
}

static void pgraph_mtl_finalize(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;

    if (pg->mtl_renderer_state) {
        mtl_presenter_destroy(pg->mtl_renderer_state->presenter);
        g_free(pg->mtl_renderer_state);
        pg->mtl_renderer_state = NULL;
    }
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
        .image_blit = pgraph_mtl_image_blit,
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
