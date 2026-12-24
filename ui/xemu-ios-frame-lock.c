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
 * the GPU's work to the screen tells where they are: it goes from what iOS
 * needs to one refresh more. What iOS needs is not known, and the least time
 * seen says little, as a few frames get there much sooner. So first move the
 * frames past the screen's refreshes once: the median time on the way round is
 * the one half a refresh before the last moment.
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
/* No frames for this long: forget where they are */
#define STALE_US (1000 * 1000)

#define REFRESH_MS (1000.0 / 60)

/* Late or early frames are counted over this many, after some to settle */
#define CHECK_FRAMES 600
#define SETTLE_FRAMES 300
/* If they do not get fewer, go round again after this time, then after more */
#define MIN_RETRY_US (30 * 1000 * 1000LL)
#define MAX_RETRY_US (480 * 1000 * 1000LL)

#define MAX_SAMPLES 1024

static struct {
    pthread_mutex_t lock;
    int64_t last_us;
    double last_shown, last_ms;
    double odd; /* Share of gaps that only a 120 Hz screen has */

    /* Going round */
    bool sweeping;
    double swept_ms;
    float samples[MAX_SAMPLES];
    unsigned int num_samples, sweep_jumps;

    /* Time to the screen to aim for (at 60 Hz), 0: not known yet */
    double target_ms;
    double jump_rate; /* Late or early frames while going round */
    double c, s; /* Mean direction, with one refresh as a full turn */
    unsigned int frames, jumps;
    int64_t swept_us, retry_us;

    /* For the log */
    double error_ms, sum_ms;
    unsigned int log_frames, log_jumps, sweeps;
} state = { .lock = PTHREAD_MUTEX_INITIALIZER,
            .sweeping = true,
            .retry_us = MIN_RETRY_US };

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

static int compare_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

static void start_sweep(void)
{
    state.sweeping = true;
    state.swept_ms = 0.0;
    state.num_samples = state.sweep_jumps = 0;
}

static void end_sweep(int64_t now)
{
    unsigned int n = state.num_samples;

    qsort(state.samples, n, sizeof(state.samples[0]), compare_float);
    state.target_ms = state.samples[n / 2];
    state.jump_rate = (double)state.sweep_jumps / n;
    state.c = state.s = 0.0;
    state.frames = state.jumps = 0;
    state.swept_us = now;
    state.sweeping = false;
    state.sweeps++;
}

/* Too many late or early frames still? Then the target may be wrong. */
static void check_result(int64_t now)
{
    if (state.frames < SETTLE_FRAMES + CHECK_FRAMES) {
        return;
    }
    if (state.jumps < 8 || state.jumps < 0.6 * state.jump_rate * CHECK_FRAMES) {
        state.retry_us = MIN_RETRY_US;
    } else if (now - state.swept_us > state.retry_us) {
        state.retry_us = MIN(state.retry_us * 2, MAX_RETRY_US);
        start_sweep();
    }
    state.frames = SETTLE_FRAMES;
    state.jumps = 0;
}

void xemu_ios_frame_lock_shown(double gpu_end, double shown, bool repeat)
{
    int64_t now = g_get_monotonic_time();
    double ms = (shown - gpu_end) * 1000.0;

    if (shown <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    if (now - state.last_us > STALE_US) {
        state.last_shown = state.last_ms = 0.0;
        state.c = state.s = 0.0;
        state.frames = state.jumps = 0;
        if (state.sweeping) {
            start_sweep();
        }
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

    if (repeat || gpu_end <= 0.0 || ms <= 0.0 || ms >= 200.0) {
        pthread_mutex_unlock(&state.lock);
        return;
    }

    /* A 120 Hz screen (while it is touched) has twice the last moments */
    bool fast = state.odd > 0.05;
    double period_ms = fast ? REFRESH_MS / 2 : REFRESH_MS;
    bool jump =
        state.last_ms > 0.0 && fabs(ms - state.last_ms) > period_ms * 0.6;
    state.last_ms = ms;
    state.log_frames++;
    state.log_jumps += jump;
    state.sum_ms += ms;

    if (state.sweeping) {
        if (fast) {
            start_sweep();
        } else {
            if (state.num_samples < MAX_SAMPLES) {
                state.samples[state.num_samples++] = ms;
            }
            state.sweep_jumps += jump;
            if (state.swept_ms >= REFRESH_MS && state.num_samples >= 100) {
                end_sweep(now);
            }
        }
    } else {
        double target_ms = state.target_ms - (REFRESH_MS - period_ms) / 2;
        double turn = 2 * M_PI * (ms - target_ms) / period_ms;
        state.c += (cos(turn) - state.c) * 0.05;
        state.s += (sin(turn) - state.s) * 0.05;
        state.error_ms = atan2(state.s, state.c) * period_ms / (2 * M_PI);
        state.frames++;
        if (state.frames > SETTLE_FRAMES) {
            state.jumps += jump;
        }
        if (!fast) {
            check_result(now);
        }
    }
    pthread_mutex_unlock(&state.lock);
}

int64_t xemu_ios_frame_lock_slew_ns(void)
{
    double slew_ms = 0.0;

    if (!xemu_ios_frame_lock_enabled()) {
        return 0;
    }
    pthread_mutex_lock(&state.lock);
    if (g_get_monotonic_time() - state.last_us < STALE_US) {
        if (state.sweeping) {
            slew_ms = MAX_SLEW_MS;
            state.swept_ms += slew_ms;
        } else if (fabs(state.error_ms) > DEADBAND_MS) {
            /* Too long: ready too early, so later vblanks, and the reverse */
            slew_ms =
                MIN(MAX(state.error_ms * GAIN, -MAX_SLEW_MS), MAX_SLEW_MS);
        }
    }
    pthread_mutex_unlock(&state.lock);
    return (int64_t)(slew_ms * 1e6);
}

void xemu_ios_frame_lock_log(void)
{
    unsigned int g[6];

    for (int i = 0; i < ARRAY_SIZE(g); i++) {
        g[i] = qatomic_xchg(&flip_gaps[i], 0);
    }
    pthread_mutex_lock(&state.lock);
    fprintf(stderr,
            "xemu_ios: frame lock: %s: frames=%u jumps=%u "
            "gpu_end_to_screen avg=%.1fms target=%.1fms error=%.1fms "
            "steady=%.0f%% sweeps=%u sweep_jumps=%.1f%% screen=%dHz | game "
            "flips: gaps<12ms=%u 12-20=%u 20-28=%u 28-36=%u 36-60=%u 60+=%u "
            "max=%ums\n",
            !xemu_ios_frame_lock_enabled() ? "off" :
            state.sweeping                 ? "measuring" :
                                             "on",
            state.log_frames, state.log_jumps,
            state.log_frames ? state.sum_ms / state.log_frames : 0.0,
            state.target_ms, state.error_ms, 100.0 * hypot(state.c, state.s),
            state.sweeps, 100.0 * state.jump_rate, state.odd > 0.05 ? 120 : 60,
            g[0], g[1], g[2], g[3], g[4], g[5], qatomic_xchg(&flip_max_ms, 0));
    state.log_frames = state.log_jumps = 0;
    state.sum_ms = 0.0;
    pthread_mutex_unlock(&state.lock);
}
