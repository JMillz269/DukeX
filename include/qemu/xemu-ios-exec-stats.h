/*
 * DukeX (iOS): counters for TCG execution bookkeeping, only while the CPU
 * profiler is on (XEMU_IOS_TCG_PROFILE=1).  Reported with the profiler's
 * 5 s lines as "xemu_ios: exec: ...".
 */
#ifndef XEMU_IOS_EXEC_STATS_H
#define XEMU_IOS_EXEC_STATS_H

#include "qemu/atomic.h"

#ifdef CONFIG_IOS
/* Frames the guest has finished and draws it has made (always counted) */
extern unsigned int xemu_ios_guest_flips, xemu_ios_guest_draws;

/* Logs the emulated CPU's state, for a game that does not start */
void xemu_ios_log_cpu(void);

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
    uint64_t tlb_reset_dirty_all; /* those that looked at the whole TLB */
    uint64_t tlb_fill;         /* TLB entries filled (page table walks) */
    uint64_t tlb_victim_hit;   /* entries swapped back from the victim TLB */
    uint64_t tlb_flush_page;   /* page or range TLB flushes */
    uint64_t jc_page_clear;    /* jump cache clears for flushed pages */
    uint64_t jc_page_scan;     /* ... that had to scan the cache */
    uint64_t lookup_kind[5];   /* i386 lookups: other, direct, ret, indirect, far */
    uint64_t xpage_links;      /* cross-page jumps linked */
    uint64_t xpage_pages;      /* ... into newly recorded pages */
    uint64_t xpage_unlink_all; /* flushes that removed all of them */
    uint64_t xpage_unlinked;   /* links removed */
    uint64_t xpage_checks;     /* flushes that re-walked the pages instead */
    uint64_t xpage_kept;       /* ... links kept by them */
    uint64_t tlb_flush_ram_range; /* watch changes, instead of full flushes */
    uint64_t flush_by[8];      /* full TLB flushes by TB_IOS_FLUSH_* */
    uint64_t cc_all;           /* helper_cc_compute_all calls */
    uint64_t cc_all_op[64];    /* ... by CC_OP */
} XemuIosExecStats;

extern XemuIosExecStats xemu_ios_exec_stats;
extern bool xemu_ios_exec_stats_on;

void xemu_ios_exec_stats_report(double seconds);

/*
 * Device access and timer counters (util/qemu-thread-posix.c), on while
 * the profiler is on: which MemoryRegions are read/written how often, from
 * the vCPU or not, with or without the BQL held; and which timer callbacks
 * run how often.
 */
#define XEMU_IOS_IO_SLOTS 128
#define XEMU_IOS_TIMER_SLOTS 64

typedef struct XemuIosIoStat {
    void *mr;
    const char *name;
    uint64_t reads, writes, vcpu, nolock;
} XemuIosIoStat;

typedef struct XemuIosTimerStat {
    void *cb;
    uint64_t count;
} XemuIosTimerStat;

extern int xemu_ios_dev_stats_on;
extern XemuIosIoStat xemu_ios_io_stats[XEMU_IOS_IO_SLOTS];
extern XemuIosTimerStat xemu_ios_timer_stats[XEMU_IOS_TIMER_SLOTS];

static inline void xemu_ios_count_io(void *mr, const char *name, bool write,
                                     bool vcpu, bool locked)
{
    unsigned h = ((uintptr_t)mr >> 6) & (XEMU_IOS_IO_SLOTS - 1);

    for (unsigned i = 0; i < XEMU_IOS_IO_SLOTS; i++) {
        XemuIosIoStat *e = &xemu_ios_io_stats[(h + i) & (XEMU_IOS_IO_SLOTS - 1)];
        void *k = qatomic_read(&e->mr);

        if (!k) {
            k = qatomic_cmpxchg(&e->mr, NULL, mr);
            if (!k) {
                e->name = name;
                k = mr;
            }
        }
        if (k == mr) {
            if (write) {
                e->writes++;
            } else {
                e->reads++;
            }
            e->vcpu += vcpu;
            e->nolock += !locked;
            return;
        }
    }
}

static inline void xemu_ios_count_timer(void *cb)
{
    unsigned h = ((uintptr_t)cb >> 4) & (XEMU_IOS_TIMER_SLOTS - 1);

    for (unsigned i = 0; i < XEMU_IOS_TIMER_SLOTS; i++) {
        XemuIosTimerStat *e =
            &xemu_ios_timer_stats[(h + i) & (XEMU_IOS_TIMER_SLOTS - 1)];
        void *k = qatomic_read(&e->cb);

        if (!k) {
            k = qatomic_cmpxchg(&e->cb, NULL, cb);
            if (!k) {
                k = cb;
            }
        }
        if (k == cb) {
            e->count++;
            return;
        }
    }
}

#define XEMU_IOS_EXEC_STAT(field) do {              \
        if (unlikely(xemu_ios_exec_stats_on)) {     \
            xemu_ios_exec_stats.field++;            \
        }                                           \
    } while (0)
#else
#define XEMU_IOS_EXEC_STAT(field) do { } while (0)
#endif

#endif
