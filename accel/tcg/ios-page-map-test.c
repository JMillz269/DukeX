/*
 * iOS: compare the direct page map with the TLB lookup in one run
 *
 * XEMU_IOS_PAGE_MAP=2 switches the page map (tcg/ios-page-map.h) on and off
 * every 20 s, so that both are measured in the same scene and at nearly the
 * same temperature. Each switch throws away all translated code. The first 5 s
 * after it are not measured, as the code is being translated again.
 *
 * The number to compare is the emulated CPU thread's CPU time per guest frame.
 * Waiting does not count, so it also shows a gain when the frame rate is
 * capped.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"

#ifdef CONFIG_IOS
#include "qemu/timer.h"
#include "qemu/xemu-ios-exec-stats.h"
#include "hw/core/cpu.h"
#include "exec/tb-flush.h"
#include "tcg/ios-page-map.h"
#include "internal-common.h"

#define SETTLE_MS 5000
#define MEASURE_MS 15000

typedef struct PageMapSample {
    int64_t wall_ns, cpu_ns;
    unsigned int flips;
} PageMapSample;

static QEMUTimer *test_timer;
static bool measuring;
static PageMapSample start;
/* Sums over the stretches measured so far: [page map on] */
static struct {
    double cpu_ms, seconds;
    unsigned int flips, count;
} sum[2];

/* On the vCPU thread, whose CPU time this reads */
static PageMapSample take_sample(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (PageMapSample) {
        .wall_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
        .cpu_ns = ts.tv_sec * NANOSECONDS_PER_SECOND + ts.tv_nsec,
        .flips = qatomic_read(&xemu_ios_guest_flips),
    };
}

static void report(void)
{
    PageMapSample end = take_sample();
    bool on = tcg_ios_page_map_on;
    double seconds = (end.wall_ns - start.wall_ns) / 1e9;
    double cpu_ms = (end.cpu_ns - start.cpu_ns) / 1e6;
    unsigned int flips = end.flips - start.flips;

    if (!flips) {
        fprintf(stderr, "xemu_ios: page map test: %s: no frames, skipped\n",
                on ? "on" : "off");
        return;
    }
    sum[on].cpu_ms += cpu_ms;
    sum[on].seconds += seconds;
    sum[on].flips += flips;
    sum[on].count++;
    fprintf(stderr, "xemu_ios: page map test: %s: %.1fs fps=%.1f "
            "cpu=%.2fms/frame busy=%.0f%%", on ? "on" : "off", seconds,
            flips / seconds, cpu_ms / flips, cpu_ms / seconds / 10);
    if (sum[0].count && sum[1].count) {
        double off_ms = sum[0].cpu_ms / sum[0].flips;
        double on_ms = sum[1].cpu_ms / sum[1].flips;

        fprintf(stderr, " | so far off=%.2fms/frame %.1ffps (%u) "
                "on=%.2fms/frame %.1ffps (%u) change=%+.1f%%",
                off_ms, sum[0].flips / sum[0].seconds, sum[0].count,
                on_ms, sum[1].flips / sum[1].seconds, sum[1].count,
                100 * (on_ms / off_ms - 1));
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
    memset(sum, 0, sizeof(sum));
    measuring = false;
    timer_mod(test_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + SETTLE_MS);
}
#endif
