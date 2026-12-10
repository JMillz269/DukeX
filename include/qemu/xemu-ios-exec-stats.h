/*
 * DukeX (iOS): counters for TCG execution bookkeeping, only while the CPU
 * profiler is on (XEMU_IOS_TCG_PROFILE=1).  Reported with the profiler's
 * 5 s lines as "xemu_ios: exec: ...".
 */
#ifndef XEMU_IOS_EXEC_STATS_H
#define XEMU_IOS_EXEC_STATS_H

#ifdef CONFIG_IOS
typedef struct XemuIosExecStats {
    uint64_t tb_exec;          /* TBs entered from cpu_exec_loop */
    uint64_t lookup_helper;    /* helper_lookup_tb_ptr calls */
    uint64_t lookup_helper_miss; /* ... that returned to the epilogue */
    uint64_t tb_lookup;        /* tb_lookup calls (both paths) */
    uint64_t jc_miss;          /* jump cache misses */
    uint64_t ht_miss;          /* hash table misses (TB must be built) */
    uint64_t tlb_flush;        /* full or by-mmuidx TLB flushes */
    uint64_t jc_flush;         /* jump cache flushes */
    uint64_t jc_scan;          /* TB invalidations handled by entry scan */
    uint64_t tlb_reset_dirty;  /* tlb_reset_dirty calls */
    uint64_t cc_all;           /* helper_cc_compute_all calls */
    uint64_t cc_all_op[64];    /* ... by CC_OP */
} XemuIosExecStats;

extern XemuIosExecStats xemu_ios_exec_stats;
extern bool xemu_ios_exec_stats_on;

void xemu_ios_exec_stats_report(double seconds);

#define XEMU_IOS_EXEC_STAT(field) do {              \
        if (unlikely(xemu_ios_exec_stats_on)) {     \
            xemu_ios_exec_stats.field++;            \
        }                                           \
    } while (0)
#else
#define XEMU_IOS_EXEC_STAT(field) do { } while (0)
#endif

#endif
