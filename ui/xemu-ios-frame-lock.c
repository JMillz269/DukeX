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
 * That is not enough when the GPU is done with some frames right after the flip
 * and with others nearly a refresh later, as in Halo (2 and 17 ms, log
 * e2f7ebdf): whatever the vblanks, those are not shown at the same refresh. So
 * wait after each flip until most frames are ready, and only then present (the
 * Metal 4 backend draws them to the screen's buffer before that, right after
 * their copy, as the next frame's work would hold that up too). Not with
 * presentDrawable:atTime:, as iOS seems to start on a frame only at that time,
 * and the drawable is not free in the meantime.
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
/*
 * Aim to be ready this much sooner: some frames are late, but none early. At
 * 120 Hz half of it, as the refresh before is that much nearer too.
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

/*
 * At 60 fps the time from the flip counts, and that has the GPU's work in it. A
 * game's intro may need 3 ms and a level 11: then every frame is a close call,
 * goes back and forth between two refreshes, and some are dropped (Hunter, log
 * c9a866d6: 4 a second for 30 s, until the lock went round again). So if this
 * many of CLOSE_FRAMES are not shown as long after the flip as the one before,
 * aim for half a refresh later at once, as far from close as it can get. A
 * single late frame is one or two of them. If that does not help, not again
 * before MIN_RETRY_US: going round will.
 */
#define CLOSE_FRAMES 120
#define MAX_CLOSE 8

/* The wait after a flip: moves until this share of frames is ready by then */
#define READY_SHARE 0.97
#define WAIT_STEP_MS 1.0
#define MAX_WAIT_MS 18.0
/*
 * Only for games that flip at most this often: at 60 fps frames queue up for
 * the screen anyway, and there is no time to wait.
 */
#define MIN_WAIT_GAP_US 28000

/*
 * At 60 fps frames wait behind others, so what is measured there (often the
 * game's intro) is wrong at 30: each has its own target. This many frames in a
 * row tell that the game changed, and this many more let the wait settle before
 * measuring.
 */
#define CHANGE_FRAMES 30
#define PACE_FRAMES 90

/* Frames that tell how long one usually takes from the flip to the screen */
#define USUAL_FRAMES 64

/* More odd gaps than this: the screen is at 120 Hz */
#define MAX_ODD 0.05
/* Once a 120 Hz screen was seen, expect it for this long */
#define FAST_US (30 * 1000 * 1000LL)
/*
 * But not if more frames than this are a whole refresh of 60 Hz sooner or later
 * than the one before, with few odd gaps: then the screen is back at 60 Hz, and
 * the target for 120 is a close call there. In Halo 2 up to half of the frames
 * were uneven like that for 40 s (log 78efc75e).
 */
#define MAX_WHOLE 0.05

/*
 * After a late frame at 60 fps every later one waits in the queue for one
 * refresh more, for good: as many come in as go out. In Hunter (log 3c019cb5)
 * that was 47 ms from the flip to the screen instead of 31, for 70% of the
 * run. So leave out one frame when that is so for this many in a row.
 */
#define QUEUED_FRAMES 60
/* If the queue is back this soon, it may be needed: try less often */
#define CALM_US (5 * 1000 * 1000LL)
#define MIN_LEAVE_OUT_US (5 * 1000 * 1000LL)
#define MAX_LEAVE_OUT_US (640 * 1000 * 1000LL)
/*
 * While measuring, the queue must be empty: the time to the screen in a queue
 * says nothing about how soon a frame can get there. Runs measured like that
 * aimed for 36-44 ms and had 5 or 6 late frames a minute, one with an empty
 * queue for 30 ms and had less than one (logs f463c07c, cf70eeba, 3c019cb5).
 * All drawables are in use with a queue, so getting one takes a while. The
 * latest frames of a round may wait for one too; hence the limit.
 */
#define SWEEP_QUEUED_US 1000
#define SWEEP_QUEUED_FRAMES 10
#define SWEEP_MAX_LEFT_OUT 20

#define MAX_SAMPLES 1024

static struct {
    pthread_mutex_t lock;
    int64_t last_us;
    double last_shown;
    double odd; /* Share of gaps that only a 120 Hz screen has */
    double whole; /* Share of frames for MAX_WHOLE */
    int64_t fast_until_us;
    bool fast;

    /* Going round */
    bool sweeping;
    double swept_ms;
    float samples[MAX_SAMPLES];
    unsigned int num_samples, sweep_left_out;

    /* The game flips at 30 fps or so, see MIN_WAIT_GAP_US */
    bool slow;
    unsigned int other_frames, pace_frames;

    /* Time to the screen to aim for (at 60 Hz), by slow; 0: not known yet */
    double target_ms[2];
    double c, s; /* Mean direction, with one refresh as a full turn */
    unsigned int frames, uneven;
    int64_t swept_us, retry_us;
    double last_ms, close_sum_ms;
    unsigned int close_frames, close_calls;
    int64_t moved_us;

    double wait_ms; /* From the flip to the present */
    float latency[USUAL_FRAMES]; /* From the flip to the screen */
    unsigned int num_latency;
    double last_latency_ms;
    double usual_ms; /* Median */

    unsigned int queued_frames;
    int64_t left_out_us, leave_out_gap_us;
    bool queue_judged; /* Whether that gap is up to date */

    /* For the log */
    double error_ms, sum_ms;
    unsigned int log_frames, log_uneven, log_waited, log_late, sweeps;
    unsigned int log_left_out, moves;
} state = { .lock = PTHREAD_MUTEX_INITIALIZER,
            .sweeping = true,
            .retry_us = MIN_RETRY_US,
            .moved_us = -MIN_RETRY_US,
            .left_out_us = -CALM_US,
            .leave_out_gap_us = MIN_LEAVE_OUT_US };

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
/* The last flip, until a present takes it, and the usual time between two */
static int64_t flip_us, flip_gap_us;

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
        int64_t usual = qatomic_read(&flip_gap_us);
        qatomic_set(&flip_gap_us, usual + (MIN(gap, 100000) - usual) / 8);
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
    state.num_samples = state.sweep_left_out = 0;
    state.queued_frames = 0;
}

static void end_sweep(int64_t now)
{
    unsigned int n = state.num_samples;

    qsort(state.samples, n, sizeof(state.samples[0]), compare_float);
    state.target_ms[state.slow] = state.samples[n / 2];
    state.queued_frames = 0;
    state.c = state.s = 0.0;
    state.frames = state.uneven = 0;
    state.swept_us = now;
    state.sweeping = false;
    state.sweeps++;
}

/* A frame got to the screen this long after its flip, at 60 fps and 60 Hz */
static void check_close(double latency_ms, int64_t now)
{
    state.close_calls += fabs(latency_ms - state.last_ms) > REFRESH_MS / 2;
    state.last_ms = latency_ms;
    state.close_sum_ms += latency_ms;
    if (++state.close_frames < CLOSE_FRAMES) {
        return;
    }
    if (state.close_calls >= MAX_CLOSE &&
        now - state.moved_us >= MIN_RETRY_US) {
        /* Between the two times, whichever refresh the old target was at */
        double mean_ms = state.close_sum_ms / state.close_frames;
        double target = state.target_ms[false] + REFRESH_MS / 2;
        target += REFRESH_MS * round((mean_ms - target) / REFRESH_MS);
        state.target_ms[false] = target;
        state.c = state.s = 0.0;
        state.frames = state.uneven = state.queued_frames = 0;
        state.moved_us = now;
        state.moves++;
    }
    state.close_frames = state.close_calls = 0;
    state.close_sum_ms = 0.0;
}

static void check_pace(void)
{
    state.pace_frames++;
    if (state.slow == xemu_ios_frame_lock_waits()) {
        state.other_frames = 0;
        return;
    }
    if (++state.other_frames < CHANGE_FRAMES) {
        return;
    }
    state.slow = !state.slow;
    state.other_frames = state.pace_frames = 0;
    state.c = state.s = 0.0;
    state.frames = state.uneven = state.num_latency = 0;
    if (state.target_ms[state.slow] > 0.0) {
        state.sweeping = false;
    } else {
        start_sweep();
    }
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
    return state.target_ms[state.slow] - (REFRESH_MS - period_ms()) / 2 +
           EARLIER_MS * period_ms() / REFRESH_MS;
}

double xemu_ios_frame_lock_take_flip(void)
{
    int64_t us = qatomic_xchg(&flip_us, 0);

    if (!us || host_time_us() - us > 25000 || !xemu_ios_frame_lock_enabled()) {
        return 0.0;
    }
    return us / 1e6;
}

bool xemu_ios_frame_lock_waits(void)
{
    return xemu_ios_frame_lock_enabled() &&
           qatomic_read(&flip_gap_us) >= MIN_WAIT_GAP_US;
}

bool xemu_ios_frame_lock_wait(double flip)
{
    int64_t left_us;

    if (flip <= 0.0) {
        return false;
    }
    pthread_mutex_lock(&state.lock);
    left_us = (int64_t)(flip * 1e6 + state.wait_ms * 1000.0) - host_time_us();
    state.log_waited += left_us > 0;
    pthread_mutex_unlock(&state.lock);
    if (left_us <= 0) {
        return false;
    }
    /* Whatever went wrong, never for long */
    g_usleep(MIN(left_us, (int64_t)(MAX_WAIT_MS * 1000)));
    return true;
}

void xemu_ios_frame_lock_ready(double flip, bool ready)
{
    if (flip <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    state.log_late += !ready;
    if (!xemu_ios_frame_lock_waits()) {
        state.wait_ms -= WAIT_STEP_MS;
    } else {
        state.wait_ms +=
            WAIT_STEP_MS * (ready ? READY_SHARE - 1.0 : READY_SHARE);
    }
    state.wait_ms = MIN(MAX(state.wait_ms, 0.0), MAX_WAIT_MS);
    pthread_mutex_unlock(&state.lock);
}

bool xemu_ios_frame_lock_leave_out(double flip)
{
    int64_t now = g_get_monotonic_time();
    bool leave_out;

    if (flip <= 0.0) {
        return false;
    }
    pthread_mutex_lock(&state.lock);
    if (state.sweeping) {
        leave_out = state.queued_frames >= SWEEP_QUEUED_FRAMES &&
                    state.sweep_left_out < SWEEP_MAX_LEFT_OUT;
        state.sweep_left_out += leave_out;
    } else {
        leave_out = state.queued_frames >= QUEUED_FRAMES &&
                    now - state.left_out_us >= state.leave_out_gap_us;
        if (leave_out) {
            state.left_out_us = now;
            state.queue_judged = false;
        }
    }
    if (leave_out) {
        state.queued_frames = 0;
        state.log_left_out++;
    }
    pthread_mutex_unlock(&state.lock);
    return leave_out;
}

void xemu_ios_frame_lock_drawable(double flip, int64_t waited_us)
{
    if (flip <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    if (state.sweeping) {
        bool queued =
            waited_us >= SWEEP_QUEUED_US && !xemu_ios_frame_lock_waits();
        state.queued_frames = queued ? state.queued_frames + 1 : 0;
    }
    pthread_mutex_unlock(&state.lock);
}

/* A frame got to the screen this long after its flip, at 60 fps */
static void note_queue(double latency_ms, int64_t now)
{
    if (state.fast || latency_ms < target_ms() + REFRESH_MS / 2) {
        state.queued_frames = 0;
    } else if (++state.queued_frames >= QUEUED_FRAMES && !state.queue_judged) {
        bool soon = now - state.left_out_us < CALM_US;
        state.leave_out_gap_us =
            soon ? MIN(state.leave_out_gap_us * 2, MAX_LEAVE_OUT_US) :
                   MIN_LEAVE_OUT_US;
        state.queue_judged = true;
    }
}

static void note_latency(double latency_ms)
{
    float sorted[USUAL_FRAMES];
    unsigned int n = MIN(state.num_latency, USUAL_FRAMES);

    if (n == USUAL_FRAMES && !state.sweeping &&
        fabs(latency_ms - state.usual_ms) > period_ms() / 2) {
        state.uneven += state.frames > SETTLE_FRAMES;
        state.log_uneven++;
    }
    if (state.num_latency) {
        double change_ms = fabs(latency_ms - state.last_latency_ms);
        int half_refreshes = (int)(change_ms / (REFRESH_MS / 2) + 0.5);
        state.whole += ((half_refreshes == 2) - state.whole) * 0.02;
    }
    state.last_latency_ms = latency_ms;
    state.latency[state.num_latency++ % USUAL_FRAMES] = latency_ms;
    n = MIN(state.num_latency, USUAL_FRAMES);
    memcpy(sorted, state.latency, n * sizeof(sorted[0]));
    qsort(sorted, n, sizeof(sorted[0]), compare_float);
    state.usual_ms = sorted[n / 2];
}

void xemu_ios_frame_lock_shown(double flip, double ready, double shown,
                               bool repeat)
{
    int64_t now = g_get_monotonic_time();
    double ms = (shown - ready) * 1000.0;

    if (shown <= 0.0) {
        return;
    }
    pthread_mutex_lock(&state.lock);
    if (now - state.last_us > STALE_US) {
        state.last_shown = 0.0;
        state.c = state.s = 0.0;
        state.frames = state.uneven = state.num_latency = 0;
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
    if (state.odd > MAX_ODD) {
        state.fast_until_us = now + FAST_US;
    } else if (state.whole > MAX_WHOLE) {
        state.fast_until_us = now;
    }
    if (state.fast != (now < state.fast_until_us)) {
        state.fast = !state.fast;
        state.whole = 0.0;
        state.c = state.s = 0.0;
        state.frames = state.uneven = state.num_latency = 0;
    }

    if (repeat || ready <= 0.0 || ms <= 0.0 || ms >= 200.0) {
        pthread_mutex_unlock(&state.lock);
        return;
    }
    check_pace();
    if (!state.slow) {
        /*
         * At 60 fps the frames in front often fill the queue. A frame then gets
         * ready just as the screen has done with one, always at the same time
         * before it is shown, however the flips move. So look at those.
         */
        if (flip <= 0.0) {
            pthread_mutex_unlock(&state.lock);
            return;
        }
        ms = (shown - flip) * 1000.0;
    }
    state.log_frames++;
    state.sum_ms += ms;

    if (flip > 0.0) {
        note_latency((shown - flip) * 1000.0);
    }

    if (state.sweeping) {
        /*
         * Not only once FAST_US is over, as frames are late until this is done:
         * a whole round without odd gaps tells that the screen is at 60 Hz.
         */
        if (state.odd > MAX_ODD || state.pace_frames < PACE_FRAMES) {
            start_sweep();
        } else {
            if (state.num_samples < MAX_SAMPLES) {
                state.samples[state.num_samples++] = ms;
            }
            if (state.swept_ms >= REFRESH_MS && state.num_samples >= 100) {
                end_sweep(now);
                state.fast_until_us = now;
                state.fast = false;
            }
        }
    } else {
        double turn = 2 * M_PI * (ms - target_ms()) / period_ms();
        state.c += (cos(turn) - state.c) * 0.05;
        state.s += (sin(turn) - state.s) * 0.05;
        state.error_ms = atan2(state.s, state.c) * period_ms() / (2 * M_PI);
        state.frames++;
        if (!state.slow) {
            note_queue(ms, now);
        }
        if (!state.fast) {
            check_result(now);
            if (!state.slow && !state.sweeping) {
                check_close(ms, now);
            }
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
            "xemu_ios: frame lock: %s: frames=%u uneven=%u "
            "%s_to_screen avg=%.1fms target=%.1fms error=%.1fms "
            "steady=%.0f%% wait=%.1fms waited=%u not_ready=%u "
            "flip_to_screen=%.1fms left_out=%u "
            "sweeps=%u moved=%u screen=%dHz | game "
            "flips: gaps<12ms=%u 12-20=%u 20-28=%u 28-36=%u 36-60=%u 60+=%u "
            "max=%ums\n",
            !xemu_ios_frame_lock_enabled() ? "off" :
            state.sweeping                 ? "measuring" :
                                             "on",
            state.log_frames, state.log_uneven, state.slow ? "ready" : "flip",
            state.log_frames ? state.sum_ms / state.log_frames : 0.0,
            target_ms(), state.error_ms, 100.0 * hypot(state.c, state.s),
            state.wait_ms, state.log_waited, state.log_late, state.usual_ms,
            state.log_left_out, state.sweeps, state.moves,
            state.fast ? 120 : 60, g[0], g[1], g[2], g[3], g[4], g[5],
            qatomic_xchg(&flip_max_ms, 0));
    state.log_frames = state.log_uneven = state.log_waited = 0;
    state.log_late = state.log_left_out = 0;
    state.sum_ms = 0.0;
    pthread_mutex_unlock(&state.lock);
}
