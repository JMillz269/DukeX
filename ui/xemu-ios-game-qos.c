/*
 * iOS: run the game's threads at low priority while frames have time to spare
 *
 * The emulated CPU and GPU threads need about 10 of the 33 ms of a frame in
 * Halo 2, and that on the performance cores at 3.6 GHz, which take most of the
 * app's CPU power (log d4367008). At utility priority iOS can use the
 * efficiency cores: slower, but there is time.
 *
 * Unlike for sound, nothing is queued that could cover a late frame. So the
 * vblank thread, which stays at normal priority, looks at each frame twice and
 * raises both threads until the frame is shown:
 * - LOOK_EARLY_NS after the vblank before the last one that it has (at 30 fps:
 *   after a third of its time), if one of them is still at work. Without this,
 *   heavy frames were 1 to 8 ms late, twice a minute (log f1bd5499).
 * - LOOK_AFTER_NS after the last one (at 30 fps: a little after half of its
 *   time), if the GPU thread is not done with it. Not right at that vblank:
 *   Halo 2 waits for it before it hands over its frames, 0.6 ms later (log
 *   8212ad1b), so all looked late.
 * And it raises them right before the vblank that a finished frame is due at.
 * The guest has to show it then, and twice its thread wanted to run but got no
 * core for 10 and 40 ms (log 5bb60d73).
 *
 * Games at 60 fps have no vblank to spare and are left out. A frame that is
 * late anyway, or many close calls, end it for a while, and for longer if that
 * happens again soon.
 *
 * Off by default. XEMU_IOS_GAME_LOW_QOS=1 turns it on.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include "xemu-ios-game-qos.h"
#include "xemu-ios-hitch.h"

/* When to look at a frame, after the last vblank before it is due */
#define LOOK_AFTER_NS (3 * SCALE_MS)
/* And after the one before that */
#define LOOK_EARLY_NS (10 * SCALE_MS)
/*
 * How long both threads together may work on a frame on average, in vblanks: at
 * normal priority to try the low one, and at that to stay there. They work side
 * by side, so 4 is all there is at 30 fps. In Halo 2 at half the usual clock
 * these are up to 1.4 and 2.3.
 */
#define MAX_BUSY 1.6
#define MAX_BUSY_LOW 3.0
/* The time between two frames, in vblanks */
#define MIN_PACE 2
#define MAX_PACE 4
/*
 * Done less than this before it is shown, and with half of the time to spare
 * that there was at normal priority: a close call, the GPU still has to draw
 */
#define CLOSE_NS (5 * SCALE_MS)
/* Close calls of the last 64 frames, more or less, that end it */
#define MAX_CLOSE 8
/* Steady for this long before the low priority */
#define STEADY_NS (10 * NANOSECONDS_PER_SECOND)
/* Not again for this long after a failure, doubled each time */
#define MIN_WAIT_NS (10 * NANOSECONDS_PER_SECOND)
#define MAX_WAIT_NS (160 * NANOSECONDS_PER_SECOND)
/*
 * It worked for this long before it failed: MIN_WAIT_NS again. Halo 2 has about
 * one late frame a minute at normal priority too.
 */
#define CALM_NS (30 * NANOSECONDS_PER_SECOND)
/* Paused, or loading: says nothing about the priority */
#define PAUSE_NS NANOSECONDS_PER_SECOND
/* Late frames to describe in one line of the log */
#define MAX_LOG_LATE 4

typedef struct FrameStats {
    unsigned int frames, late;
    int64_t spare_ns, min_spare_ns;
    int64_t busy_ns, max_busy_ns;
} FrameStats;

typedef struct LateFrame {
    bool low, raised;
    bool was_busy[XEMU_IOS_GAME_THREADS]; /* when it was raised */
    int64_t gap_ns, ready_ns; /* since the flip before: shown, ready */
    int64_t busy_ns[XEMU_IOS_GAME_THREADS];
} LateFrame;

static struct {
    pthread_mutex_t lock;

    pthread_t threads[XEMU_IOS_GAME_THREADS];
    /*
     * The threads ask for utility priority themselves, as one thread cannot
     * lower another. An override raises them: held at normal priority.
     */
    pthread_override_t overrides[XEMU_IOS_GAME_THREADS];
    unsigned int registered; /* bit mask */
    bool no_override; /* It failed: the threads have to go back themselves */

    int64_t interval_ns; /* between vblanks */
    int64_t flip_ns, ready_ns; /* The last flip; since when the next can come */
    /* CPU time of the threads: at the last flip or ready frame, for this one */
    int64_t cpu_ns[XEMU_IOS_GAME_THREADS], busy_ns[XEMU_IOS_GAME_THREADS];
    double avg_busy_ns[2]; /* at normal and at low priority */
    double avg_spare_ns; /* at normal priority */
    unsigned int pace; /* Vblanks from flip to flip */
    unsigned int usual_pace; /* The last one that two frames in a row had */
    int64_t steady_since_ns, low_since_ns, failed_ns, wait_ns;
    bool low; /* Low priority but for frames that need more */
    bool raised; /* This frame does */
    /* Did not just wait for something, when this frame was raised */
    bool was_busy[XEMU_IOS_GAME_THREADS];
    double close_calls; /* of the last frames, times 64 */

    /* For the log */
    FrameStats stats[2]; /* at normal and at low priority */
    unsigned int log_raised, log_early, log_close, log_ended;
    unsigned int log_was_busy[XEMU_IOS_GAME_THREADS];
    LateFrame late[MAX_LOG_LATE];
    unsigned int log_late;
    int64_t log_low_ns, log_since_ns;
} state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wait_ns = MIN_WAIT_NS,
};

static bool enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *env = getenv("XEMU_IOS_GAME_LOW_QOS");
        cached = env && atoi(env);
    }
    return cached;
}

/* With the lock held, from any thread */
static void set_normal_priority(bool normal)
{
    if (state.registered != (1 << XEMU_IOS_GAME_THREADS) - 1) {
        return;
    }
    for (int i = 0; i < XEMU_IOS_GAME_THREADS; i++) {
        if (normal && !state.overrides[i]) {
            state.overrides[i] = pthread_override_qos_class_start_np(
                state.threads[i], QOS_CLASS_DEFAULT, 0);
            if (!state.overrides[i] && !state.no_override) {
                state.no_override = true;
                fprintf(stderr, "xemu_ios: game qos: cannot raise threads\n");
            }
        } else if (!normal && state.overrides[i]) {
            pthread_override_qos_class_end_np(state.overrides[i]);
            state.overrides[i] = NULL;
        }
    }
}

/* On one of the threads, with the lock held */
static void raise_self_if_failed(void)
{
    static __thread bool done;

    if (state.no_override && !done) {
        done = true;
        pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
    }
}

void xemu_ios_game_qos_register(XemuIosGameThread which)
{
    xemu_ios_hitch_register(which);
    pthread_mutex_lock(&state.lock);
    if (!enabled()) {
        pthread_mutex_unlock(&state.lock);
        return;
    }
    pthread_override_t override = pthread_override_qos_class_start_np(
        pthread_self(), QOS_CLASS_DEFAULT, 0);
    bool ok =
        override && pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0;
    if (ok) {
        state.threads[which] = pthread_self();
        state.overrides[which] = override;
        state.registered |= 1 << which;
    } else if (override) {
        pthread_override_qos_class_end_np(override);
    }
    pthread_mutex_unlock(&state.lock);
    fprintf(stderr, "xemu_ios: game qos: %s thread %s\n",
            which == XEMU_IOS_GAME_CPU ? "CPU" : "GPU",
            ok ? "can run at utility priority" : "keeps its normal priority");
}

void xemu_ios_game_qos_unregister(XemuIosGameThread which)
{
    pthread_mutex_lock(&state.lock);
    if (state.registered & (1 << which)) {
        set_normal_priority(true);
        state.low = state.raised = false;
        state.registered &= ~(1 << which);
        if (state.overrides[which]) {
            pthread_override_qos_class_end_np(state.overrides[which]);
            state.overrides[which] = NULL;
        }
    }
    pthread_mutex_unlock(&state.lock);
}

static void set_low(bool low, int64_t now)
{
    if (state.low == low) {
        return;
    }
    if (low) {
        state.low_since_ns = now;
    } else {
        state.log_low_ns += now - MAX(state.low_since_ns, state.log_since_ns);
    }
    state.low = low;
    state.raised = false;
    state.close_calls = 0.0;
    if (low) {
        state.avg_busy_ns[1] = state.avg_busy_ns[0];
    }
    state.steady_since_ns = now;
    set_normal_priority(!low);
}

/* The low priority did not work out: not again too soon */
static void give_up(int64_t now)
{
    state.wait_ns = now - state.low_since_ns > CALM_NS ?
                        MIN_WAIT_NS :
                        MIN(state.wait_ns * 2, MAX_WAIT_NS);
    state.failed_ns = now;
    state.log_ended++;
    set_low(false, now);
}

/* On that thread, with the lock held */
static void note_cpu_time(XemuIosGameThread which)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    int64_t now = ts.tv_sec * NANOSECONDS_PER_SECOND + ts.tv_nsec;
    state.busy_ns[which] = now - state.cpu_ns[which];
    state.cpu_ns[which] = now;
}

/* Before anything is reset for the next frame */
static void note_late(int64_t gap, int64_t spare)
{
    if (state.log_late == MAX_LOG_LATE) {
        return;
    }
    LateFrame *l = &state.late[state.log_late++];
    *l = (LateFrame){
        .low = state.low,
        .raised = state.raised,
        .gap_ns = gap,
        .ready_ns = gap - spare,
    };
    memcpy(l->was_busy, state.was_busy, sizeof(l->was_busy));
    memcpy(l->busy_ns, state.busy_ns, sizeof(l->busy_ns));
}

void xemu_ios_game_qos_ready(void)
{
    pthread_mutex_lock(&state.lock);
    note_cpu_time(XEMU_IOS_GAME_GPU);
    if (!state.ready_ns) {
        state.ready_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    raise_self_if_failed();
    pthread_mutex_unlock(&state.lock);
}

void xemu_ios_game_qos_flip(void)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    int64_t busy_ns[XEMU_IOS_GAME_THREADS];
    bool late = false;

    pthread_mutex_lock(&state.lock);
    raise_self_if_failed();
    note_cpu_time(XEMU_IOS_GAME_CPU);
    memcpy(busy_ns, state.busy_ns, sizeof(busy_ns));

    int64_t gap = now - state.flip_ns;
    int64_t spare = state.ready_ns ? now - state.ready_ns : 0;
    state.flip_ns = now;
    state.ready_ns = 0;
    if (!state.interval_ns) {
        pthread_mutex_unlock(&state.lock);
        return;
    }

    unsigned int pace =
        MAX((gap + state.interval_ns / 2) / state.interval_ns, 1);
    if (gap > PAUSE_NS) {
        set_low(false, now);
        state.pace = 0;
        state.steady_since_ns = now;
    } else if (pace != state.pace) {
        if (pace > state.pace && state.pace) {
            state.stats[state.low].late++;
            late = state.pace >= MIN_PACE;
            if (late) {
                note_late(gap, spare);
            }
            /*
             * By more than a frame's time: that is the game itself, loading.
             * The threads were raised long before.
             */
            if (state.low && pace <= 2 * state.pace) {
                give_up(now);
            }
        }
        set_low(false, now);
        state.pace = pace;
        state.steady_since_ns = now;
    } else {
        int64_t busy = busy_ns[XEMU_IOS_GAME_CPU] + busy_ns[XEMU_IOS_GAME_GPU];
        state.usual_pace = pace;
        FrameStats *s = &state.stats[state.low];
        s->min_spare_ns = s->frames ? MIN(s->min_spare_ns, spare) : spare;
        s->spare_ns += spare;
        s->max_busy_ns = MAX(s->max_busy_ns, busy);
        s->busy_ns += busy;
        s->frames++;
        double *avg_busy = &state.avg_busy_ns[state.low];
        *avg_busy += (busy - *avg_busy) / 64;

        if (state.low) {
            bool close = spare < MIN(CLOSE_NS, state.avg_spare_ns / 2);
            state.log_close += close;
            state.close_calls += close - state.close_calls / 64;
            if (state.close_calls > MAX_CLOSE ||
                *avg_busy > MAX_BUSY_LOW * state.interval_ns) {
                give_up(now);
            } else if (state.raised) {
                state.raised = false;
                set_normal_priority(false);
            }
        } else {
            state.avg_spare_ns += (spare - state.avg_spare_ns) / 64;
            if (pace < MIN_PACE || pace > MAX_PACE || !spare) {
                state.steady_since_ns = now;
            } else if (now - state.steady_since_ns >= STEADY_NS &&
                       (!state.failed_ns ||
                        now - state.failed_ns >= state.wait_ns) &&
                       *avg_busy < MAX_BUSY * state.interval_ns &&
                       state.registered == (1 << XEMU_IOS_GAME_THREADS) - 1 &&
                       !state.no_override) {
                set_low(true, now);
            }
        }
    }
    pthread_mutex_unlock(&state.lock);
    xemu_ios_hitch_flip(late, gap, busy_ns);
}

/* Whether a frame is due at the vblank at @next_ns, and not done yet */
/* Whether the frame is due at a vblank, or at most this many after it */
static bool is_due(int64_t vblank_ns, int vblanks)
{
    return vblank_ns - state.flip_ns >=
           (state.pace - vblanks) * state.interval_ns - state.interval_ns / 2;
}

/* The same if it is not ready, at low priority */
static bool is_missing(int64_t next_ns, int vblanks)
{
    return state.low && !state.raised && !state.ready_ns &&
           is_due(next_ns, vblanks);
}

void xemu_ios_game_qos_before_vblank(int64_t vblank_ns)
{
    pthread_mutex_lock(&state.lock);
    if (state.low && !state.raised && state.ready_ns && is_due(vblank_ns, 0)) {
        state.raised = true;
        memset(state.was_busy, 0, sizeof(state.was_busy));
        set_normal_priority(true);
    }
    pthread_mutex_unlock(&state.lock);
}

int64_t xemu_ios_game_qos_vblank(int64_t next_ns, int64_t interval_ns)
{
    pthread_mutex_lock(&state.lock);
    state.interval_ns = interval_ns;
    /* The guest may be about to show a frame: the early look is for the next */
    int64_t after_ns = is_missing(next_ns, 0) ? LOOK_AFTER_NS :
                       state.low              ? LOOK_EARLY_NS :
                                                0;
    pthread_mutex_unlock(&state.lock);
    return after_ns ? next_ns - interval_ns + after_ns : 0;
}

/* Whether a thread runs or wants to run, and does not wait for something */
static bool is_busy(XemuIosGameThread which)
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

    return thread_info(pthread_mach_thread_np(state.threads[which]),
                       THREAD_BASIC_INFO, (thread_info_t)&info,
                       &count) == KERN_SUCCESS &&
           info.run_state == TH_STATE_RUNNING;
}

void xemu_ios_game_qos_check(int64_t next_ns)
{
    pthread_mutex_lock(&state.lock);
    if (is_missing(next_ns, 1)) {
        bool last = is_missing(next_ns, 0), busy = false;

        for (int i = 0; i < XEMU_IOS_GAME_THREADS; i++) {
            state.was_busy[i] = is_busy(i);
            busy |= state.was_busy[i];
        }
        if (last || busy) {
            state.raised = true;
            state.log_raised++;
            state.log_early += !last;
            for (int i = 0; i < XEMU_IOS_GAME_THREADS; i++) {
                state.log_was_busy[i] += state.was_busy[i];
            }
            set_normal_priority(true);
        }
    }
    pthread_mutex_unlock(&state.lock);
}

static double avg_ms(int64_t sum_ns, unsigned int frames)
{
    return frames ? sum_ns / 1e6 / frames : 0.0;
}

bool xemu_ios_game_qos_is_due(int64_t vblank_ns)
{
    pthread_mutex_lock(&state.lock);
    bool due = state.usual_pace >= MIN_PACE && state.usual_pace <= MAX_PACE &&
               vblank_ns - state.flip_ns >=
                   state.usual_pace * state.interval_ns - state.interval_ns / 2;
    pthread_mutex_unlock(&state.lock);
    return due;
}

bool xemu_ios_game_qos_is_late(void)
{
    pthread_mutex_lock(&state.lock);
    int64_t gap = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - state.flip_ns;
    bool late = gap > state.usual_pace * state.interval_ns + 2 * SCALE_MS &&
                gap < PAUSE_NS;
    pthread_mutex_unlock(&state.lock);
    return late;
}

void xemu_ios_game_qos_log(void)
{
    static const char *const names[] = { "normal", "low" };
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    g_autoptr(GString) line = g_string_new("xemu_ios: game qos: ");

    pthread_mutex_lock(&state.lock);
    if (state.low) {
        state.log_low_ns += now - MAX(state.low_since_ns, state.log_since_ns);
    }
    g_string_append_printf(
        line, "%s: low=%d%% raised=%u close=%u ended=%u wait=%ds pace=%u",
        state.no_override ? "failed" :
        enabled()         ? "on" :
                            "off",
        state.log_since_ns ?
            (int)(state.log_low_ns * 100 / (now - state.log_since_ns)) :
            0,
        state.log_raised, state.log_close, state.log_ended,
        (int)(state.wait_ns / NANOSECONDS_PER_SECOND), state.pace);
    for (int i = 0; i < ARRAY_SIZE(state.stats); i++) {
        const FrameStats *s = &state.stats[i];
        g_string_append_printf(
            line,
            " | %s: frames=%u late=%u spare avg=%.1fms min=%.1fms "
            "busy avg=%.1fms max=%.1fms",
            names[i], s->frames, s->late, avg_ms(s->spare_ns, s->frames),
            s->min_spare_ns / 1e6, avg_ms(s->busy_ns, s->frames),
            s->max_busy_ns / 1e6);
    }
    g_string_append_printf(line, " | raised early=%u busy: cpu=%u gpu=%u",
                           state.log_early,
                           state.log_was_busy[XEMU_IOS_GAME_CPU],
                           state.log_was_busy[XEMU_IOS_GAME_GPU]);
    for (int i = 0; i < state.log_late; i++) {
        const LateFrame *l = &state.late[i];
        g_string_append_printf(
            line, " | late: %s %.1fms ready=%.1fms cpu=%.1fms gpu=%.1fms",
            names[l->low], l->gap_ns / 1e6, l->ready_ns / 1e6,
            l->busy_ns[XEMU_IOS_GAME_CPU] / 1e6,
            l->busy_ns[XEMU_IOS_GAME_GPU] / 1e6);
        if (l->raised) {
            g_string_append_printf(
                line, " raised (cpu %s, gpu %s)",
                l->was_busy[XEMU_IOS_GAME_CPU] ? "busy" : "waits",
                l->was_busy[XEMU_IOS_GAME_GPU] ? "busy" : "waits");
        }
    }
    memset(state.stats, 0, sizeof(state.stats));
    memset(state.log_was_busy, 0, sizeof(state.log_was_busy));
    state.log_late = 0;
    state.log_raised = state.log_early = 0;
    state.log_close = state.log_ended = 0;
    state.log_low_ns = 0;
    state.log_since_ns = now;
    pthread_mutex_unlock(&state.lock);
    fprintf(stderr, "%s\n", line->str);
}
