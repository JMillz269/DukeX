/*
 * iOS: keep the guest's refresh in step with the screen's
 *
 * The guest gets its vblanks from a timer, and the screen refreshes on its
 * own. A frame is ready some time after the guest's flip, which varies by a
 * few ms with the GPU's work, and is shown at the next refresh it can still
 * make. When that is often a close call, every other frame is a refresh late
 * or early: in Halo (30 fps, log b7ba9452) 9 of 150 frames.
 *
 * So move the guest's vblanks, by at most 0.3% of their distance, until frames
 * are ready half a refresh before the last moment. The time from the end of
 * the GPU's work to the screen says how close it was: never less than what iOS
 * needs, up to one refresh more.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include <math.h>
#include <pthread.h>
#include "xemu-ios-frame-lock.h"

/* Per vblank. Halving the distance to the target takes about a second. */
#define GAIN 0.01
#define MAX_SLEW_MS 0.05
/* Close enough */
#define DEADBAND_MS 0.5
/* The least time to the screen may have grown: forget it this fast, per frame
 */
#define LEAK_MS 0.001
/* No frames for this long: start over, and stop moving */
#define STALE_US (1000 * 1000)

#define REFRESH_MS (1000.0 / 60)

static struct {
    pthread_mutex_t lock;
    bool valid;
    double least_ms, average_ms, period_ms;
    double odd; /* Share of gaps that only a 120 Hz screen has */
    double last_shown;
    int64_t last_us;
    int slew_ns;
    unsigned int frames;
} state = { .lock = PTHREAD_MUTEX_INITIALIZER, .period_ms = REFRESH_MS };

/* Between flips, as in the renderer's on-screen line; the last: longest */
static unsigned int flip_gaps[6], flip_max_ms;

bool xemu_ios_frame_lock_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_FRAME_LOCK");
        cached = !(v && v[0] == '0');
        fprintf(stderr, "xemu_ios: frame lock: %s\n", cached ? "on" : "off");
    }
    return cached;
}

void xemu_ios_frame_lock_flip(void)
{
    static int64_t last_us;
    int64_t now = g_get_monotonic_time();
    int64_t gap = now - last_us;

    if (last_us) {
        int i = gap < 12000 ? 0 :
                gap < 20000 ? 1 :
                gap < 28000 ? 2 :
                gap < 36000 ? 3 :
                gap < 60000 ? 4 :
                              5;
        qatomic_inc(&flip_gaps[i]);
        if (gap / 1000 > qatomic_read(&flip_max_ms)) {
            qatomic_set(&flip_max_ms, (unsigned int)(gap / 1000));
        }
    }
    last_us = now;
}

void xemu_ios_frame_lock_shown(double gpu_end, double shown, bool repeat)
{
    int64_t now = g_get_monotonic_time();

    if (shown <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    if (now - state.last_us > STALE_US) {
        state.valid = false;
        state.last_shown = 0.0;
    }
    state.last_us = now;

    if (state.last_shown > 0.0 && shown > state.last_shown) {
        double gap_ms = (shown - state.last_shown) * 1000.0;
        if (gap_ms < 100.0) {
            int half_refreshes = (int)(gap_ms / (REFRESH_MS / 2) + 0.5);
            state.odd += ((half_refreshes & 1) - state.odd) * 0.02;
        }
    }
    state.last_shown = MAX(shown, state.last_shown);
    state.period_ms = state.odd > 0.05 ? REFRESH_MS / 2 : REFRESH_MS;

    double to_screen_ms = (shown - gpu_end) * 1000.0;
    if (!repeat && gpu_end > 0.0 && to_screen_ms > 0.0 &&
        to_screen_ms < 200.0) {
        if (!state.valid) {
            state.valid = true;
            state.least_ms = state.average_ms = to_screen_ms;
        }
        state.least_ms = MIN(state.least_ms + LEAK_MS, to_screen_ms);
        /* More than a refresh longer: it waited behind another frame */
        to_screen_ms = MIN(to_screen_ms, state.least_ms + state.period_ms);
        state.average_ms += (to_screen_ms - state.average_ms) * 0.05;
        state.frames++;

        /* Too long: ready too early, so later vblanks, and the reverse */
        double error =
            state.average_ms - (state.least_ms + state.period_ms / 2);
        double slew = 0.0;
        if (fabs(error) > DEADBAND_MS) {
            slew = MIN(MAX(error * GAIN, -MAX_SLEW_MS), MAX_SLEW_MS);
        }
        state.slew_ns = (int)(slew * 1e6);
    }
    pthread_mutex_unlock(&state.lock);
}

int64_t xemu_ios_frame_lock_slew_ns(void)
{
    int64_t slew = 0;

    if (!xemu_ios_frame_lock_enabled()) {
        return 0;
    }
    pthread_mutex_lock(&state.lock);
    if (state.valid && g_get_monotonic_time() - state.last_us < STALE_US) {
        slew = state.slew_ns;
    }
    pthread_mutex_unlock(&state.lock);
    return slew;
}

void xemu_ios_frame_lock_log(void)
{
    unsigned int g[6];

    for (int i = 0; i < ARRAY_SIZE(g); i++) {
        g[i] = qatomic_xchg(&flip_gaps[i], 0);
    }
    pthread_mutex_lock(&state.lock);
    fprintf(stderr,
            "xemu_ios: frame lock: %s: frames=%u gpu_end_to_screen avg=%.1fms "
            "least=%.1fms target=%.1fms slew=%dus/vblank screen=%dHz | game "
            "flips: gaps<12ms=%u 12-20=%u 20-28=%u 28-36=%u 36-60=%u 60+=%u "
            "max=%ums\n",
            xemu_ios_frame_lock_enabled() ? "on" : "off", state.frames,
            state.average_ms, state.least_ms,
            state.least_ms + state.period_ms / 2, state.slew_ns / 1000,
            state.period_ms < 10.0 ? 120 : 60, g[0], g[1], g[2], g[3], g[4],
            g[5], qatomic_xchg(&flip_max_ms, 0));
    state.frames = 0;
    pthread_mutex_unlock(&state.lock);
}
