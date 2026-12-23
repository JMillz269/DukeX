/*
 * iOS: compare the direct page map with the TLB lookup in one run
 *
 * XEMU_IOS_PAGE_MAP=2 switches the page map (tcg/ios-page-map.h) on and off
 * every 10 s. Each switch throws away all translated code. The first 3 s after
 * it are not measured, as the code is being translated again; the next 7 s are
 * one stretch.
 *
 * The number to compare is the emulated CPU thread's CPU time per guest frame.
 * A phone that heats up lowers its clock, and scenes change, by more than the
 * page map can gain. So a stretch is only compared with the average of the two
 * next to it, which cancels a steady drift, and not at all if one of the three
 * was not limited by the CPU (menus, loading, light scenes) or if the draws
 * per frame show that the scene changed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>

#ifdef CONFIG_IOS
#include "qemu/timer.h"
#include "qemu/xemu-ios-exec-stats.h"
#include "hw/core/cpu.h"
#include "exec/tb-flush.h"
#include "tcg/ios-page-map.h"
#include "internal-common.h"

#define SETTLE_MS 3000
#define MEASURE_MS 7000
/* Share of the time the thread has to be running to count as the limit */
#define MIN_BUSY 0.85
/* Most the draws per frame may differ between compared stretches */
#define MAX_SCENE_CHANGE 1.15

typedef struct PageMapSample {
    int64_t wall_ns, cpu_ns;
    unsigned int flips, draws;
} PageMapSample;

typedef struct PageMapStretch {
    bool on, usable;
    double cpu_ms;  /* per frame */
    double draws;   /* per frame */
} PageMapStretch;

static QEMUTimer *test_timer;
static bool measuring;
static PageMapSample start;
static PageMapStretch last[3]; /* newest at the end */
/* Natural logs of CPU time with the map on relative to off */
static double sum, sum_squares;
static unsigned int count;

/* On the vCPU thread, whose CPU time this reads */
static PageMapSample take_sample(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (PageMapSample) {
        .wall_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
        .cpu_ns = ts.tv_sec * NANOSECONDS_PER_SECOND + ts.tv_nsec,
        .flips = qatomic_read(&xemu_ios_guest_flips),
        .draws = qatomic_read(&xemu_ios_guest_draws),
    };
}

/*
 * Compare the middle one of the last three stretches with its neighbours.
 * Returns why not, or NULL with the change in CPU time (-0.05: 5% less with
 * the map on).
 */
static const char *compare_last(double *change)
{
    double lo = last[1].draws, hi = last[1].draws, ratio;

    for (int i = 0; i < 3; i++) {
        if (!last[i].usable) {
            return "needs three CPU-limited stretches in a row";
        }
        lo = MIN(lo, last[i].draws);
        hi = MAX(hi, last[i].draws);
    }
    if (hi > lo * MAX_SCENE_CHANGE) {
        return "scene changed";
    }
    ratio = log(last[1].cpu_ms / ((last[0].cpu_ms + last[2].cpu_ms) / 2));
    if (!last[1].on) {
        ratio = -ratio;
    }
    sum += ratio;
    sum_squares += ratio * ratio;
    count++;
    *change = exp(ratio) - 1;
    return NULL;
}

static void report(void)
{
    PageMapSample end = take_sample();
    double seconds = (end.wall_ns - start.wall_ns) / 1e9;
    double cpu_ms = (end.cpu_ns - start.cpu_ns) / 1e6;
    unsigned int flips = end.flips - start.flips;
    double frames = MAX(flips, 1);
    double busy = cpu_ms / seconds / 1000;
    double change;
    const char *why_not;

    last[0] = last[1];
    last[1] = last[2];
    last[2] = (PageMapStretch) {
        .on = tcg_ios_page_map_on,
        .usable = flips && busy >= MIN_BUSY,
        .cpu_ms = cpu_ms / frames,
        .draws = (end.draws - start.draws) / frames,
    };
    fprintf(stderr, "xemu_ios: page map test: %s: %.1fs fps=%.1f "
            "cpu=%.2fms/frame draws=%.0f/frame busy=%.0f%% | ",
            last[2].on ? "on" : "off", seconds, flips / seconds,
            last[2].cpu_ms, last[2].draws, busy * 100);
    why_not = compare_last(&change);
    if (why_not) {
        fprintf(stderr, "not compared (%s)", why_not);
    } else {
        fprintf(stderr, "map on: %+.1f%% CPU time", change * 100);
    }
    if (count) {
        double mean = sum / count;

        fprintf(stderr, " | average %+.1f%%", (exp(mean) - 1) * 100);
        if (count > 1) {
            double variance = (sum_squares - count * mean * mean) / (count - 1);

            /* Neighbours share stretches, so this is a rough guide */
            fprintf(stderr, " +-%.1f",
                    100 * sqrt(MAX(variance, 0) / count));
        }
        fprintf(stderr, " (%u)", count);
    }
    fprintf(stderr, "\n");
}

/* On the vCPU thread, with no translated code running */
static void test_step(CPUState *cpu, run_on_cpu_data data)
{
    int64_t next;

    if (measuring) {
        report();
        tcg_ios_page_map_select(!tcg_ios_page_map_on);
        tb_flush__exclusive_or_serial();
        next = SETTLE_MS;
    } else {
        start = take_sample();
        next = MEASURE_MS;
    }
    measuring = !measuring;
    timer_mod(test_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + next);
}

static void test_timer_cb(void *opaque)
{
    if (first_cpu) {
        async_safe_run_on_cpu(first_cpu, test_step, RUN_ON_CPU_NULL);
    } else {
        timer_mod(test_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + SETTLE_MS);
    }
}

void tlb_ios_page_map_test_init(void)
{
    if (!test_timer) {
        test_timer = timer_new_ms(QEMU_CLOCK_REALTIME, test_timer_cb, NULL);
    }
    memset(last, 0, sizeof(last));
    sum = sum_squares = 0;
    count = 0;
    measuring = false;
    timer_mod(test_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + SETTLE_MS);
}
#endif
