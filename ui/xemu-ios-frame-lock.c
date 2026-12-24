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
 * Some frames are ready so much sooner than most that they make the refresh
 * before (1 of 19 in log 7db90d87), and leave a long gap behind them. So each
 * frame also gets a time before which iOS must not show it.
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
/* Aim to be ready this much sooner: early frames are held back, late ones not
 */
#define EARLIER_MS 2.0
/* No frames for this long: forget where they are */
#define STALE_US (1000 * 1000)

#define REFRESH_MS (1000.0 / 60)

/*
 * If this many of CHECK_FRAMES (after some to settle) are not shown at their
 * refresh, the target may be wrong: go round again, but not too often.
 */
#define CHECK_FRAMES 600
#define SETTLE_FRAMES 300
#define MAX_UNEVEN (CHECK_FRAMES / 5)
#define MIN_RETRY_US (30 * 1000 * 1000LL)
#define MAX_RETRY_US (480 * 1000 * 1000LL)

/* Frames that tell how long one usually takes from the flip */
#define USUAL_FRAMES 64
/* One in this many is not held back, to see whether that is still needed */
#define PROBE_FRAMES 256

#define MAX_HOLD_US 60000

/* Once a 120 Hz screen was seen, expect it for this long */
#define FAST_US (30 * 1000 * 1000LL)

#define MAX_SAMPLES 1024

static struct {
    pthread_mutex_t lock;
    int64_t last_us;
    double last_shown;
    double odd; /* Share of gaps that only a 120 Hz screen has */
    int64_t fast_until_us;
    bool fast;

    /* Going round */
    bool sweeping;
    double swept_ms;
    float samples[MAX_SAMPLES];
    unsigned int num_samples;

    /* Time to the screen to aim for (at 60 Hz), 0: not known yet */
    double target_ms;
    double c, s; /* Mean direction, with one refresh as a full turn */
    unsigned int frames, uneven;
    int64_t swept_us, retry_us;

    /* From the flip to the end of the GPU's work and to the screen */
    float ready[USUAL_FRAMES], latency[USUAL_FRAMES];
    unsigned int num_usual;
    double ready_ms; /* Median */
    bool placed; /* refreshes is known */
    int refreshes; /* On top of ready_ms and target_ms() */
    double probe; /* Flip of the frame that was not held back */
    unsigned int since_probe, probes_sooner;

    /* For the log */
    double error_ms, sum_ms;
    unsigned int log_frames, log_uneven, log_held, sweeps;
} state = { .lock = PTHREAD_MUTEX_INITIALIZER,
            .sweeping = true,
            .retry_us = MIN_RETRY_US };

/* The clock of CACurrentMediaTime and of the times Metal reports, in us */
static int64_t host_time_us(void)
{
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000;
#else
    return g_get_monotonic_time();
#endif
}

/* Between flips, as in the renderer's on-screen line; the last: longest */
static unsigned int flip_gaps[6], flip_max_ms;
/* The last flip, until a present takes it */
static int64_t flip_us;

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
    int64_t now = host_time_us();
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
    qatomic_set(&flip_us, now);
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
    state.num_samples = 0;
}

static void end_sweep(int64_t now)
{
    unsigned int n = state.num_samples;

    qsort(state.samples, n, sizeof(state.samples[0]), compare_float);
    state.target_ms = state.samples[n / 2];
    state.c = state.s = 0.0;
    state.frames = state.uneven = 0;
    state.swept_us = now;
    state.sweeping = false;
    state.sweeps++;
}

static void check_result(int64_t now)
{
    if (state.frames < SETTLE_FRAMES + CHECK_FRAMES) {
        return;
    }
    if (state.uneven < MAX_UNEVEN) {
        state.retry_us = MIN_RETRY_US;
    } else if (now - state.swept_us > state.retry_us) {
        state.retry_us = MIN(state.retry_us * 2, MAX_RETRY_US);
        start_sweep();
    }
    state.frames = SETTLE_FRAMES;
    state.uneven = 0;
}

/* A 120 Hz screen (while it is touched) has twice the last moments */
static double period_ms(void)
{
    return state.fast ? REFRESH_MS / 2 : REFRESH_MS;
}

/*
 * Time from the end of the GPU's work to the screen to aim for. Only where it
 * is within a refresh counts: it was measured with frames that may have waited
 * behind others.
 */
static double target_ms(void)
{
    return state.target_ms - (REFRESH_MS - period_ms()) / 2 + EARLIER_MS;
}

static bool is_steady(void)
{
    return !state.sweeping && hypot(state.c, state.s) >= 0.5 &&
           fabs(state.error_ms) <= period_ms() / 4;
}

/* Time from the flip to the screen of most frames */
static double usual_ms(void)
{
    return state.ready_ms + target_ms() + state.refreshes * period_ms();
}

double xemu_ios_frame_lock_present(double *flip)
{
    int64_t us = qatomic_xchg(&flip_us, 0);
    int64_t now = host_time_us();
    double hold = 0.0;

    *flip = 0.0;
    if (!us || now - us > 25000 || !xemu_ios_frame_lock_enabled()) {
        return 0.0;
    }
    *flip = us / 1e6;
    pthread_mutex_lock(&state.lock);
    if (g_get_monotonic_time() - state.last_us < STALE_US && state.placed &&
        is_steady()) {
        if (++state.since_probe >= (state.probes_sooner ? 8 : PROBE_FRAMES)) {
            state.since_probe = 0;
            state.probe = *flip;
        } else {
            /* After the refresh before its own */
            hold = *flip + (usual_ms() - period_ms() / 2) / 1000.0;
        }
    }
    pthread_mutex_unlock(&state.lock);
    /* Whatever went wrong, never hold a frame back for long */
    return hold < (now + MAX_HOLD_US) / 1e6 ? hold : 0.0;
}

static double median(const float *values, unsigned int n)
{
    float sorted[USUAL_FRAMES];

    memcpy(sorted, values, n * sizeof(sorted[0]));
    qsort(sorted, n, sizeof(sorted[0]), compare_float);
    return sorted[n / 2];
}

/* A frame was ready and shown this long after its flip */
static void note_latency(double flip, double ready_ms, double latency_ms)
{
    if (state.placed && is_steady()) {
        double off_ms = latency_ms - usual_ms();
        bool uneven = fabs(off_ms) > period_ms() / 2;

        state.uneven += state.frames > SETTLE_FRAMES && uneven;
        state.log_uneven += uneven;
        state.log_held +=
            ready_ms - state.ready_ms < EARLIER_MS - period_ms() / 2;
        if (flip == state.probe && fabs(ready_ms - state.ready_ms) < 3.0) {
            /* Twice in a row, as a few frames get to the screen sooner */
            bool sooner = off_ms < -period_ms() / 2;
            state.probes_sooner = sooner ? state.probes_sooner + 1 : 0;
            if (state.probes_sooner == 2) {
                state.probes_sooner = 0;
                state.refreshes--;
            }
        }
    }

    unsigned int i = state.num_usual++ % USUAL_FRAMES;
    state.ready[i] = ready_ms;
    state.latency[i] = latency_ms;
    unsigned int n = MIN(state.num_usual, USUAL_FRAMES);
    state.ready_ms = median(state.ready, n);
    if (state.num_usual % (USUAL_FRAMES / 2) == 0 && is_steady()) {
        if (!state.placed) {
            state.refreshes = 0;
        }
        state.refreshes +=
            lrint((median(state.latency, n) - usual_ms()) / period_ms());
        state.placed = true;
    }
}

void xemu_ios_frame_lock_shown(double flip, double gpu_end, double shown,
                               bool repeat)
{
    int64_t now = g_get_monotonic_time();
    double ms = (shown - gpu_end) * 1000.0;

    if (shown <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    if (now - state.last_us > STALE_US) {
        state.last_shown = 0.0;
        state.c = state.s = 0.0;
        state.frames = state.uneven = state.num_usual = 0;
        state.placed = false;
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
    if (state.odd > 0.05) {
        state.fast_until_us = now + FAST_US;
    }
    if (state.fast != (now < state.fast_until_us)) {
        state.fast = !state.fast;
        state.c = state.s = 0.0;
        state.frames = state.uneven = state.num_usual = 0;
        state.placed = false;
    }

    if (repeat || gpu_end <= 0.0 || ms <= 0.0 || ms >= 200.0) {
        pthread_mutex_unlock(&state.lock);
        return;
    }
    state.log_frames++;
    state.sum_ms += ms;

    if (flip > 0.0) {
        note_latency(flip, (gpu_end - flip) * 1000.0, (shown - flip) * 1000.0);
    }

    if (state.sweeping) {
        if (state.fast) {
            start_sweep();
        } else {
            if (state.num_samples < MAX_SAMPLES) {
                state.samples[state.num_samples++] = ms;
            }
            if (state.swept_ms >= REFRESH_MS && state.num_samples >= 100) {
                end_sweep(now);
            }
        }
    } else {
        double turn = 2 * M_PI * (ms - target_ms()) / period_ms();
        state.c += (cos(turn) - state.c) * 0.05;
        state.s += (sin(turn) - state.s) * 0.05;
        state.error_ms = atan2(state.s, state.c) * period_ms() / (2 * M_PI);
        state.frames++;
        if (!state.fast) {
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
            "xemu_ios: frame lock: %s: frames=%u uneven=%u held=%u "
            "gpu_end_to_screen avg=%.1fms target=%.1fms error=%.1fms "
            "steady=%.0f%% flip_to_ready=%.1fms flip_to_screen=%.1fms "
            "sweeps=%u screen=%dHz | game "
            "flips: gaps<12ms=%u 12-20=%u 20-28=%u 28-36=%u 36-60=%u 60+=%u "
            "max=%ums\n",
            !xemu_ios_frame_lock_enabled() ? "off" :
            state.sweeping                 ? "measuring" :
                                             "on",
            state.log_frames, state.log_uneven, state.log_held,
            state.log_frames ? state.sum_ms / state.log_frames : 0.0,
            target_ms(), state.error_ms, 100.0 * hypot(state.c, state.s),
            state.ready_ms, state.placed ? usual_ms() : 0.0, state.sweeps,
            state.fast ? 120 : 60, g[0], g[1], g[2], g[3], g[4], g[5],
            qatomic_xchg(&flip_max_ms, 0));
    state.log_frames = state.log_uneven = state.log_held = 0;
    state.sum_ms = 0.0;
    pthread_mutex_unlock(&state.lock);
}
