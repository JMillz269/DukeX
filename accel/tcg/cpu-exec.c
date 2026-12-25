/*
 *  emulator main execution loop
 *
 *  Copyright (c) 2003-2005 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/qemu-print.h"
#include "qapi/error.h"
#include "qapi/type-helpers.h"
#include "hw/core/cpu.h"
#include "accel/tcg/cpu-ops.h"
#include "accel/tcg/helper-retaddr.h"
#include "trace.h"
#include "disas/disas.h"
#include "exec/cpu-common.h"
#include "exec/cpu-interrupt.h"
#include "exec/page-protection.h"
#include "exec/mmap-lock.h"
#include "qemu/xemu-ios-exec-stats.h"
#include "exec/translation-block.h"
#include "tcg/tcg.h"
#ifdef CONFIG_IOS
#include "qemu/cacheflush.h"
#include "tcg/ios-direct.h"
#include "tcg/ios-jit.h"
#endif
#include "qemu/atomic.h"
#include "qemu/rcu.h"
#include "exec/log.h"
#include "qemu/main-loop.h"
#include "exec/icount.h"
#include "exec/replay-core.h"
#include "system/tcg.h"
#include "exec/helper-proto-common.h"
#include "tcg-accel-ops.h"
#include "tb-jmp-cache.h"
#include "tb-hash.h"
#include "tb-code-hash.h"
#include "tb-context.h"
#include "tb-internal.h"
#include "internal-common.h"

#ifdef CONFIG_IOS
static void ios_tcg_log_guest_bytes(CPUState *cpu, vaddr pc)
{
    uint8_t bytes[32];
    int ret;

    ret = cpu_memory_rw_debug(cpu, pc, bytes, sizeof(bytes), false);
    if (ret != 0) {
        fprintf(stderr,
                "xemu_ios: tcg guest bytes pc=0x%016" VADDR_PRIx
                " unavailable ret=%d\n",
                pc, ret);
        return;
    }

    fprintf(stderr,
            "xemu_ios: tcg guest bytes pc=0x%016" VADDR_PRIx
            " %02x %02x %02x %02x %02x %02x %02x %02x"
            " %02x %02x %02x %02x %02x %02x %02x %02x"
            " %02x %02x %02x %02x %02x %02x %02x %02x"
            " %02x %02x %02x %02x %02x %02x %02x %02x\n",
            pc,
            bytes[0], bytes[1], bytes[2], bytes[3],
            bytes[4], bytes[5], bytes[6], bytes[7],
            bytes[8], bytes[9], bytes[10], bytes[11],
            bytes[12], bytes[13], bytes[14], bytes[15],
            bytes[16], bytes[17], bytes[18], bytes[19],
            bytes[20], bytes[21], bytes[22], bytes[23],
            bytes[24], bytes[25], bytes[26], bytes[27],
            bytes[28], bytes[29], bytes[30], bytes[31]);
}

static uint32_t ios_tcg_env_limit(const char *name, uint32_t fallback)
{
    const char *value = getenv(name);
    char *end = NULL;
    unsigned long parsed;

    if (!value || !*value) {
        return fallback;
    }

    parsed = strtoul(value, &end, 10);
    if (end == value || parsed == 0) {
        return fallback;
    }

    if (parsed > CF_COUNT_MASK) {
        parsed = CF_COUNT_MASK;
    }

    return (uint32_t)parsed;
}

static bool ios_tcg_env_enabled(const char *name)
{
    const char *value = getenv(name);

    return value && *value &&
           g_ascii_strcasecmp(value, "0") != 0 &&
           g_ascii_strcasecmp(value, "false") != 0 &&
           g_ascii_strcasecmp(value, "off") != 0 &&
           g_ascii_strcasecmp(value, "no") != 0;
}

static bool ios_tcg_env_present(const char *name)
{
    const char *value = getenv(name);

    return value && *value;
}

static uint32_t ios_tcg_insn_limit(CPUState *cpu)
{
    static uint32_t normal_limit;
    static uint32_t interrupt_limit;
    static gsize initialized;

    if (g_once_init_enter(&initialized)) {
        normal_limit = ios_tcg_env_limit("XEMU_IOS_TCG_MAX_INSNS", 1);
        interrupt_limit = ios_tcg_env_limit("XEMU_IOS_TCG_IRQ_INSNS", 1);
        fprintf(stderr,
                "xemu_ios: tcg insn limits normal=%u interrupt=%u\n",
                normal_limit, interrupt_limit);
        g_once_init_leave(&initialized, 1);
    }

    if (qatomic_read(&cpu->interrupt_request) ||
        qatomic_read(&cpu->exit_request)) {
        return interrupt_limit;
    }

    return normal_limit;
}

/*
 * These are checked for every block the CPU loop looks up, so read the
 * environment once: getenv() scans the whole environment each call, which
 * cost about 18% of the vCPU thread's time.
 */
static bool ios_tcg_limit_blocks_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        cached = ios_tcg_env_present("XEMU_IOS_TCG_MAX_INSNS") ||
                 ios_tcg_env_present("XEMU_IOS_TCG_IRQ_INSNS");
    }
    return cached;
}

static bool ios_tcg_nochain_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        cached = ios_tcg_env_enabled("XEMU_IOS_TCG_NOCHAIN");
    }
    return cached;
}

static void ios_tcg_log_tb(CPUState *cpu, const TCGTBCPUState *s,
                           const TranslationBlock *tb, bool generated)
{
    static int trace_enabled = -1;
    static uint64_t tb_exec_count;
    static uint64_t tb_gen_count;
    static int64_t last_log_us;
    static bool dumped_spin_area;

    if (trace_enabled < 0) {
        const char *value = getenv("XEMU_IOS_TCG_TRACE");
        trace_enabled = value && g_str_equal(value, "1");
    }
    if (!trace_enabled) {
        return;
    }

    uint64_t exec_count = ++tb_exec_count;

    if (generated) {
        tb_gen_count++;
    }

    if (generated && !dumped_spin_area &&
        s->pc >= 0x0000000080024000ULL && s->pc < 0x0000000080024800ULL) {
        dumped_spin_area = true;
        ios_tcg_log_guest_bytes(cpu, s->pc);
    }

    if (exec_count > 16 && (exec_count & 0x3ffff) != 0) {
        return;
    }

    int64_t now = g_get_monotonic_time();
    if (exec_count > 16 && now - last_log_us < G_USEC_PER_SEC) {
        return;
    }

    last_log_us = now;
    fprintf(stderr,
            "xemu_ios: tcg heartbeat cpu=%d exec=%" PRIu64
            " gen=%" PRIu64 " new=%d pc=0x%016" VADDR_PRIx
            " tb_pc=0x%016" VADDR_PRIx " cs=0x%016" PRIx64
            " flags=0x%08x cflags=0x%08x size=%u icount=%u"
            " halted=%d irq=0x%x\n",
            cpu->cpu_index, exec_count, tb_gen_count, generated ? 1 : 0,
            s->pc, tb->pc, tb->cs_base, tb->flags, tb_cflags(tb),
            tb->size, tb->icount, cpu->halted,
            qatomic_read(&cpu->interrupt_request));
}

static bool ios_tcg_trace_tb_exit(vaddr pc)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("XEMU_IOS_TCG_EXIT_TRACE");
        enabled = env && strcmp(env, "0") != 0;
    }

    return enabled &&
           (pc == 0x00000000800550bcULL ||
            (pc >= 0x000000008002ed00ULL &&
             pc <= 0x000000008002f450ULL) ||
            (pc >= 0x0000000080053100ULL &&
             pc <= 0x0000000080053300ULL));
}
#endif

/* -icount align implementation. */

typedef struct SyncClocks {
    int64_t diff_clk;
    int64_t last_cpu_icount;
    int64_t realtime_clock;
} SyncClocks;

#if !defined(CONFIG_USER_ONLY)
/* Allow the guest to have a max 3ms advance.
 * The difference between the 2 clocks could therefore
 * oscillate around 0.
 */
#define VM_CLOCK_ADVANCE 3000000
#define THRESHOLD_REDUCE 1.5
#define MAX_DELAY_PRINT_RATE 2000000000LL
#define MAX_NB_PRINTS 100

int64_t max_delay;
int64_t max_advance;

static void align_clocks(SyncClocks *sc, CPUState *cpu)
{
    int64_t cpu_icount;

    if (!icount_align_option) {
        return;
    }

    cpu_icount = cpu->icount_extra + cpu->neg.icount_decr.u16.low;
    sc->diff_clk += icount_to_ns(sc->last_cpu_icount - cpu_icount);
    sc->last_cpu_icount = cpu_icount;

    if (sc->diff_clk > VM_CLOCK_ADVANCE) {
#ifndef _WIN32
        struct timespec sleep_delay, rem_delay;
        sleep_delay.tv_sec = sc->diff_clk / 1000000000LL;
        sleep_delay.tv_nsec = sc->diff_clk % 1000000000LL;
        if (nanosleep(&sleep_delay, &rem_delay) < 0) {
            sc->diff_clk = rem_delay.tv_sec * 1000000000LL + rem_delay.tv_nsec;
        } else {
            sc->diff_clk = 0;
        }
#else
        Sleep(sc->diff_clk / SCALE_MS);
        sc->diff_clk = 0;
#endif
    }
}

static void print_delay(const SyncClocks *sc)
{
    static float threshold_delay;
    static int64_t last_realtime_clock;
    static int nb_prints;

    if (icount_align_option &&
        sc->realtime_clock - last_realtime_clock >= MAX_DELAY_PRINT_RATE &&
        nb_prints < MAX_NB_PRINTS) {
        if ((-sc->diff_clk / (float)1000000000LL > threshold_delay) ||
            (-sc->diff_clk / (float)1000000000LL <
             (threshold_delay - THRESHOLD_REDUCE))) {
            threshold_delay = (-sc->diff_clk / 1000000000LL) + 1;
            qemu_printf("Warning: The guest is now late by %.1f to %.1f seconds\n",
                        threshold_delay - 1,
                        threshold_delay);
            nb_prints++;
            last_realtime_clock = sc->realtime_clock;
        }
    }
}

static void init_delay_params(SyncClocks *sc, CPUState *cpu)
{
    if (!icount_align_option) {
        return;
    }
    sc->realtime_clock = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT);
    sc->diff_clk = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - sc->realtime_clock;
    sc->last_cpu_icount
        = cpu->icount_extra + cpu->neg.icount_decr.u16.low;
    if (sc->diff_clk < max_delay) {
        max_delay = sc->diff_clk;
    }
    if (sc->diff_clk > max_advance) {
        max_advance = sc->diff_clk;
    }

    /* Print every 2s max if the guest is late. We limit the number
       of printed messages to NB_PRINT_MAX(currently 100) */
    print_delay(sc);
}
#else
static void align_clocks(SyncClocks *sc, const CPUState *cpu)
{
}

static void init_delay_params(SyncClocks *sc, const CPUState *cpu)
{
}
#endif /* CONFIG USER ONLY */

struct tb_desc {
    TCGTBCPUState s;
    CPUArchState *env;
    tb_page_addr_t page_addr0;
};

static bool tb_lookup_cmp(const void *p, const void *d)
{
    const TranslationBlock *tb = p;
    const struct tb_desc *desc = d;

    if ((tb_cflags(tb) & CF_PCREL || tb->pc == desc->s.pc) &&
        tb_page_addr0(tb) == desc->page_addr0 &&
        tb->cs_base == desc->s.cs_base &&
        tb->flags == desc->s.flags &&
        (tb_cflags(tb) & ~CF_INVALID) == desc->s.cflags) {
        /* check next page if needed */
        tb_page_addr_t tb_phys_page1 = tb_page_addr1(tb);
        if (tb_phys_page1 == -1) {
            return true;
        } else {
            tb_page_addr_t phys_page1;
            vaddr virt_page1;

            /*
             * We know that the first page matched, and an otherwise valid TB
             * encountered an incomplete instruction at the end of that page,
             * therefore we know that generating a new TB from the current PC
             * must also require reading from the next page -- even if the
             * second pages do not match, and therefore the resulting insn
             * is different for the new TB.  Therefore any exception raised
             * here by the faulting lookup is not premature.
             */
            virt_page1 = TARGET_PAGE_ALIGN(desc->s.pc);
            phys_page1 = get_page_addr_code(desc->env, virt_page1);
            if (tb_phys_page1 == phys_page1) {
                return true;
            }
        }
    }
    return false;
}

static TranslationBlock *
tb_htable_lookup_common(CPUState *cpu, TCGTBCPUState s, const struct qht *ht,
                        qht_lookup_func_t func)
{
    tb_page_addr_t phys_pc;
    struct tb_desc desc;
    uint32_t h;

    desc.s = s;
    desc.env = cpu_env(cpu);
    phys_pc = get_page_addr_code(desc.env, s.pc);
    if (phys_pc == -1) {
        return NULL;
    }
    desc.page_addr0 = phys_pc;
    h = tb_hash_func(phys_pc, (s.cflags & CF_PCREL ? 0 : s.pc),
                     s.flags, s.cs_base, s.cflags);
    return qht_lookup_custom(ht, &desc, h, func);
}

static TranslationBlock *tb_htable_lookup(CPUState *cpu, TCGTBCPUState s)
{
    return tb_htable_lookup_common(cpu, s, &tb_ctx.htable, tb_lookup_cmp);
}

static bool inv_tb_lookup_cmp(const void *p, const void *d)
{
    const TranslationBlock *tb = p;
    const struct tb_desc *desc = d;

    return tb_lookup_cmp(p, d) &&
           tb->ihash == tb_ihash(desc->env, desc->s.pc, tb);
}

TranslationBlock *inv_tb_htable_lookup(CPUState *cpu, TCGTBCPUState s)
{
    return tb_htable_lookup_common(cpu, s, &tb_ctx.inv_htable, inv_tb_lookup_cmp);
}

/**
 * tb_lookup:
 * @cpu: CPU that will execute the returned translation block
 * @pc: guest PC
 * @cs_base: arch-specific value associated with translation block
 * @flags: arch-specific translation block flags
 * @cflags: CF_* flags
 *
 * Look up a translation block inside the QHT using @pc, @cs_base, @flags and
 * @cflags. Uses @cpu's tb_jmp_cache. Might cause an exception, so have a
 * longjmp destination ready.
 *
 * Returns: an existing translation block or NULL.
 */
static inline TranslationBlock *tb_lookup(CPUState *cpu, TCGTBCPUState s)
{
    TranslationBlock *tb;
    CPUJumpCache *jc;
    uint32_t hash;

    /* we should never be trying to look up an INVALID tb */
    tcg_debug_assert(!(s.cflags & CF_INVALID));

    hash = tb_jmp_cache_hash_func(s.pc, s.cs_base);
    jc = cpu->tb_jmp_cache;

    XEMU_IOS_EXEC_STAT(tb_lookup);
    tb = qatomic_read(&jc->array[hash].tb);
    if (likely(tb &&
               jc->array[hash].pc == s.pc &&
               tb->cs_base == s.cs_base &&
               tb->flags == s.flags &&
               tb_cflags(tb) == s.cflags)) {
        goto hit;
    }

    XEMU_IOS_EXEC_STAT(jc_miss);
    tb = tb_htable_lookup(cpu, s);
    if (tb == NULL) {
        XEMU_IOS_EXEC_STAT(ht_miss);
        return NULL;
    }

    jc->array[hash].pc = s.pc;
    qatomic_set(&jc->array[hash].tb, tb);
#ifdef CONFIG_IOS
    tb_jc_ios_note_page(s.pc);
#endif

hit:
    /*
     * As long as tb is not NULL, the contents are consistent.  Therefore,
     * the virtual PC has to match for non-CF_PCREL translations.
     */
    assert((tb_cflags(tb) & CF_PCREL) || tb->pc == s.pc);
    return tb;
}

static void log_cpu_exec(vaddr pc, CPUState *cpu,
                         const TranslationBlock *tb)
{
    if (qemu_log_in_addr_range(pc)) {
        qemu_log_mask(CPU_LOG_EXEC,
                      "Trace %d: %p [%08" PRIx64
                      "/%016" VADDR_PRIx "/%08x/%08x] %s\n",
                      cpu->cpu_index, tb->tc.ptr, tb->cs_base, pc,
                      tb->flags, tb->cflags, lookup_symbol(pc));

        if (qemu_loglevel_mask(CPU_LOG_TB_CPU)) {
            FILE *logfile = qemu_log_trylock();
            if (logfile) {
                int flags = CPU_DUMP_CCOP;

                if (qemu_loglevel_mask(CPU_LOG_TB_FPU)) {
                    flags |= CPU_DUMP_FPU;
                }
                if (qemu_loglevel_mask(CPU_LOG_TB_VPU)) {
                    flags |= CPU_DUMP_VPU;
                }
                cpu_dump_state(cpu, logfile, flags);
                qemu_log_unlock(logfile);
            }
        }
    }
}

static bool check_for_breakpoints_slow(CPUState *cpu, vaddr pc,
                                       uint32_t *cflags)
{
    CPUBreakpoint *bp;
    bool match_page = false;

    /*
     * Singlestep overrides breakpoints.
     * This requirement is visible in the record-replay tests, where
     * we would fail to make forward progress in reverse-continue.
     *
     * TODO: gdb singlestep should only override gdb breakpoints,
     * so that one could (gdb) singlestep into the guest kernel's
     * architectural breakpoint handler.
     */
    if (cpu->singlestep_enabled) {
        return false;
    }

    QTAILQ_FOREACH(bp, &cpu->breakpoints, entry) {
        /*
         * If we have an exact pc match, trigger the breakpoint.
         * Otherwise, note matches within the page.
         */
        if (pc == bp->pc) {
            bool match_bp = false;

            if (bp->flags & BP_GDB) {
                match_bp = true;
            } else if (bp->flags & BP_CPU) {
#ifdef CONFIG_USER_ONLY
                g_assert_not_reached();
#else
                const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
                assert(tcg_ops->debug_check_breakpoint);
                match_bp = tcg_ops->debug_check_breakpoint(cpu);
#endif
            }

            if (match_bp) {
                cpu->exception_index = EXCP_DEBUG;
                return true;
            }
        } else if (((pc ^ bp->pc) & TARGET_PAGE_MASK) == 0) {
            match_page = true;
        }
    }

    /*
     * Within the same page as a breakpoint, single-step,
     * returning to helper_lookup_tb_ptr after each insn looking
     * for the actual breakpoint.
     *
     * TODO: Perhaps better to record all of the TBs associated
     * with a given virtual page that contains a breakpoint, and
     * then invalidate them when a new overlapping breakpoint is
     * set on the page.  Non-overlapping TBs would not be
     * invalidated, nor would any TB need to be invalidated as
     * breakpoints are removed.
     */
    if (match_page) {
        *cflags = (*cflags & ~CF_COUNT_MASK) | CF_NO_GOTO_TB | CF_BP_PAGE | 1;
    }
    return false;
}

static inline bool check_for_breakpoints(CPUState *cpu, vaddr pc,
                                         uint32_t *cflags)
{
    return unlikely(!QTAILQ_EMPTY(&cpu->breakpoints)) &&
        check_for_breakpoints_slow(cpu, pc, cflags);
}

/**
 * helper_lookup_tb_ptr: quick check for next tb
 * @env: current cpu state
 *
 * Look for an existing TB matching the current cpu state.
 * If found, return the code pointer.  If not found, return
 * the tcg epilogue so that we return into cpu_tb_exec.
 */
const void *HELPER(lookup_tb_ptr)(CPUArchState *env)
{
    CPUState *cpu = env_cpu(env);
    TranslationBlock *tb;

    /*
     * By definition we've just finished a TB, so I/O is OK.
     * Avoid the possibility of calling cpu_io_recompile() if
     * a page table walk triggered by tb_lookup() calling
     * probe_access_internal() happens to touch an MMIO device.
     * The next TB, if we chain to it, will clear the flag again.
     */
    cpu->neg.can_do_io = true;
    XEMU_IOS_EXEC_STAT(lookup_helper);

    TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
    s.cflags = curr_cflags(cpu);

    if (check_for_breakpoints(cpu, s.pc, &s.cflags)) {
        cpu_loop_exit(cpu);
    }

    tb = tb_lookup(cpu, s);
    if (tb == NULL) {
        XEMU_IOS_EXEC_STAT(lookup_helper_miss);
        return tcg_code_gen_epilogue;
    }

    if (qemu_loglevel_mask(CPU_LOG_TB_CPU | CPU_LOG_EXEC)) {
        log_cpu_exec(s.pc, cpu, tb);
    }

    return tb->tc.ptr;
}

#ifdef CONFIG_IOS
bool tb_ios_inline_lookup_allowed(CPUState *cpu)
{
    return tb_ios_inline_lookup && tb_jmp_cache_ios_mixed &&
           !qatomic_read(&one_insn_per_tb) &&
           !qemu_loglevel_mask(CPU_LOG_TB_NOCHAIN | CPU_LOG_TB_CPU |
                               CPU_LOG_EXEC);
}

TranslationBlock *tb_ios_direct_lookup(CPUState *cpu, vaddr pc,
                                       uint64_t cs_base, uint32_t flags)
{
    TCGTBCPUState s = {
        .pc = pc, .flags = flags, .cflags = cpu->tcg_cflags,
        .cs_base = cs_base,
    };

    /* The main loop takes care of these */
    if (cpu->singlestep_enabled || qatomic_read(&one_insn_per_tb) ||
        !QTAILQ_EMPTY(&cpu->breakpoints)) {
        return NULL;
    }
    cpu->neg.can_do_io = true;
    XEMU_IOS_EXEC_STAT(lookup_helper);
    return tb_lookup(cpu, s);
}

const void *tb_ios_lookup_ptr(CPUState *cpu, vaddr pc, uint64_t cs_base,
                              uint32_t flags, unsigned kind)
{
    TranslationBlock *tb;

    if (unlikely(xemu_ios_exec_stats_on)) {
        xemu_ios_exec_stats.lookup_kind[kind < 5 ? kind : 0]++;
    }
    /* Anything that curr_cflags() or the generic helper would handle */
    if (unlikely(cpu->singlestep_enabled || qatomic_read(&one_insn_per_tb) ||
                 qemu_loglevel_mask(CPU_LOG_TB_NOCHAIN | CPU_LOG_TB_CPU |
                                    CPU_LOG_EXEC) ||
                 !QTAILQ_EMPTY(&cpu->breakpoints))) {
        return HELPER(lookup_tb_ptr)(cpu_env(cpu));
    }

    cpu->neg.can_do_io = true;
    XEMU_IOS_EXEC_STAT(lookup_helper);

    TCGTBCPUState s = {
        .pc = pc, .flags = flags, .cflags = cpu->tcg_cflags,
        .cs_base = cs_base,
    };
    tb = tb_lookup(cpu, s);
    if (tb == NULL) {
        XEMU_IOS_EXEC_STAT(lookup_helper_miss);
        return tcg_code_gen_epilogue;
    }
    return tb->tc.ptr;
}
#endif

/* Return the current PC from CPU, which may be cached in TB. */
static vaddr log_pc(CPUState *cpu, const TranslationBlock *tb)
{
    if (tb_cflags(tb) & CF_PCREL) {
        return cpu->cc->get_pc(cpu);
    } else {
        return tb->pc;
    }
}

/* Execute a TB, and fix up the CPU state afterwards if necessary */
/*
 * Disable CFI checks.
 * TCG creates binary blobs at runtime, with the transformed code.
 * A TB is a blob of binary code, created at runtime and called with an
 * indirect function call. Since such function did not exist at compile time,
 * the CFI runtime has no way to verify its signature and would fail.
 * TCG is not considered a security-sensitive part of QEMU so this does not
 * affect the impact of CFI in environment with high security requirements
 */
static inline TranslationBlock * QEMU_DISABLE_CFI
cpu_tb_exec(CPUState *cpu, TranslationBlock *itb, int *tb_exit)
{
    uintptr_t ret;
    TranslationBlock *last_tb;
    const void *tb_ptr = itb->tc.ptr;

    if (qemu_loglevel_mask(CPU_LOG_TB_CPU | CPU_LOG_EXEC)) {
        log_cpu_exec(log_pc(cpu, itb), cpu, itb);
    }

    qemu_thread_jit_execute();
    XEMU_IOS_EXEC_STAT(tb_exec);
    ret = tcg_qemu_tb_exec(cpu_env(cpu), tb_ptr);
    cpu->neg.can_do_io = true;
    qemu_plugin_disable_mem_helpers(cpu);
    /*
     * TODO: Delay swapping back to the read-write region of the TB
     * until we actually need to modify the TB.  The read-only copy,
     * coming from the rx region, shares the same host TLB entry as
     * the code that executed the exit_tb opcode that arrived here.
     * If we insist on touching both the RX and the RW pages, we
     * double the host TLB pressure.
     */
    last_tb = tcg_splitwx_to_rw((void *)(ret & ~TB_EXIT_MASK));
    *tb_exit = ret & TB_EXIT_MASK;

    trace_exec_tb_exit(last_tb, *tb_exit);

    if (*tb_exit > TB_EXIT_IDX1) {
        /* We didn't start executing this TB (eg because the instruction
         * counter hit zero); we must restore the guest PC to the address
         * of the start of the TB.
         */
        CPUClass *cc = cpu->cc;
        const TCGCPUOps *tcg_ops = cc->tcg_ops;

        if (tcg_ops->synchronize_from_tb) {
            tcg_ops->synchronize_from_tb(cpu, last_tb);
        } else {
            tcg_debug_assert(!(tb_cflags(last_tb) & CF_PCREL));
            assert(cc->set_pc);
            cc->set_pc(cpu, last_tb->pc);
        }
        if (qemu_loglevel_mask(CPU_LOG_EXEC)) {
            vaddr pc = log_pc(cpu, last_tb);
            if (qemu_log_in_addr_range(pc)) {
                qemu_log("Stopped execution of TB chain before %p [%016"
                         VADDR_PRIx "] %s\n",
                         last_tb->tc.ptr, pc, lookup_symbol(pc));
            }
        }
    }

    /*
     * If gdb single-step, and we haven't raised another exception,
     * raise a debug exception.  Single-step with another exception
     * is handled in cpu_handle_exception.
     */
    if (unlikely(cpu->singlestep_enabled) && cpu->exception_index == -1) {
        cpu->exception_index = EXCP_DEBUG;
        cpu_loop_exit(cpu);
    }

    return last_tb;
}


static void cpu_exec_enter(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

    if (tcg_ops->cpu_exec_enter) {
        tcg_ops->cpu_exec_enter(cpu);
    }
}

static void cpu_exec_exit(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

    if (tcg_ops->cpu_exec_exit) {
        tcg_ops->cpu_exec_exit(cpu);
    }
}

static void cpu_exec_longjmp_cleanup(CPUState *cpu)
{
    /* Non-buggy compilers preserve this; assert the correct value. */
    g_assert(cpu == current_cpu);

#ifdef CONFIG_USER_ONLY
    clear_helper_retaddr();
    if (have_mmap_lock()) {
        mmap_unlock();
    }
#else
    /*
     * For softmmu, a tlb_fill fault during translation will land here,
     * and we need to release any page locks held.  In system mode we
     * have one tcg_ctx per thread, so we know it was this cpu doing
     * the translation.
     *
     * Alternative 1: Install a cleanup to be called via an exception
     * handling safe longjmp.  It seems plausible that all our hosts
     * support such a thing.  We'd have to properly register unwind info
     * for the JIT for EH, rather that just for GDB.
     *
     * Alternative 2: Set and restore cpu->jmp_env in tb_gen_code to
     * capture the cpu_loop_exit longjmp, perform the cleanup, and
     * jump again to arrive here.
     */
    if (tcg_ctx->gen_tb) {
        tb_unlock_pages(tcg_ctx->gen_tb);
        tcg_ctx->gen_tb = NULL;
    }
#endif
    if (bql_locked()) {
        bql_unlock();
    }
    assert_no_pages_locked();
}

void cpu_exec_step_atomic(CPUState *cpu)
{
    TranslationBlock *tb;
    int tb_exit;

    if (sigsetjmp(cpu->jmp_env, 0) == 0) {
        start_exclusive();
        g_assert(cpu == current_cpu);
        g_assert(!cpu->running);
        cpu->running = true;

        TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
        s.cflags = curr_cflags(cpu);

        /* Execute in a serial context. */
        s.cflags &= ~CF_PARALLEL;
        /* After 1 insn, return and release the exclusive lock. */
        s.cflags |= CF_NO_GOTO_TB | CF_NO_GOTO_PTR | 1;
        /*
         * No need to check_for_breakpoints here.
         * We only arrive in cpu_exec_step_atomic after beginning execution
         * of an insn that includes an atomic operation we can't handle.
         * Any breakpoint for this insn will have been recognized earlier.
         */

        tb = tb_lookup(cpu, s);
        if (tb == NULL) {
            mmap_lock();
            tb = tb_gen_code(cpu, s);
            mmap_unlock();
        }

        cpu_exec_enter(cpu);
        /* execute the generated code */
        trace_exec_tb(tb, s.pc);
        cpu_tb_exec(cpu, tb, &tb_exit);
        cpu_exec_exit(cpu);
    } else {
        cpu_exec_longjmp_cleanup(cpu);
    }

    /*
     * As we start the exclusive region before codegen we must still
     * be in the region if we longjump out of either the codegen or
     * the execution.
     */
    g_assert(cpu_in_exclusive_context(cpu));
    cpu->running = false;
    end_exclusive();
}

void tb_set_jmp_target(TranslationBlock *tb, int n, uintptr_t addr)
{
    /*
     * Get the rx view of the structure, from which we find the
     * executable code address, and tb_target_set_jmp_target can
     * produce a pc-relative displacement to jmp_target_addr[n].
     */
    const TranslationBlock *c_tb = tcg_splitwx_to_rx(tb);
    uintptr_t offset = tb->jmp_insn_offset[n];
    uintptr_t jmp_rx = (uintptr_t)tb->tc.ptr + offset;
    uintptr_t jmp_rw = jmp_rx - tcg_splitwx_diff;

    tb->jmp_target_addr[n] = addr;
#ifdef CONFIG_IOS
    if (xemu_ios_universal_jit_needs_copy() &&
        !xemu_ios_universal_jit_copy_code(
            (void *)tcg_splitwx_to_rx(&tb->jmp_target_addr[n]),
            &tb->jmp_target_addr[n], sizeof(tb->jmp_target_addr[n]))) {
        error_report("Universal.js failed to copy TCG branch metadata into RX memory");
        exit(1);
    }
#endif
    tb_target_set_jmp_target(c_tb, n, jmp_rx, jmp_rw);
#ifdef CONFIG_IOS
    if (xemu_ios_universal_jit_needs_copy() &&
        !xemu_ios_universal_jit_copy_code((void *)jmp_rx, (void *)jmp_rw, 4)) {
        error_report("Universal.js failed to copy TCG branch patch into RX memory");
        exit(1);
    }
#endif
}

#ifdef CONFIG_IOS
void tb_ios_set_fast_jump(TranslationBlock *tb, int n, TranslationBlock *next)
{
    uintptr_t jmp_rx = (uintptr_t)tb->tc.ptr + tb->ios_fast_jmp[n];
    uintptr_t jmp_rw = jmp_rx - tcg_splitwx_diff;
    intptr_t to_stub = tb->ios_fast_stub[n] - tb->ios_fast_jmp[n];
    intptr_t diff = to_stub;

    if (!tb->ios_fast_jmp[n]) {
        return;
    }
    if (next && next->ios_fast_off) {
        diff = (uintptr_t)next->tc.ptr + next->ios_fast_off - jmp_rx;
        if (diff != sextract64(diff, 0, 28)) {
            diff = to_stub; /* out of reach of a branch */
        }
    }
    qatomic_set((uint32_t *)jmp_rw, deposit32(0x14000000, 0, 26, diff >> 2));
    if (xemu_ios_universal_jit_needs_copy() &&
        !xemu_ios_universal_jit_copy_code((void *)jmp_rx, (void *)jmp_rw, 4)) {
        error_report("Universal.js failed to copy a direct jump into RX memory");
        exit(1);
    }
    flush_idcache_range(jmp_rx, jmp_rw, 4);
}
#endif

static inline void tb_add_jump(TranslationBlock *tb, int n,
                               TranslationBlock *tb_next)
{
    uintptr_t old;

    qemu_thread_jit_write();
    assert(n < ARRAY_SIZE(tb->jmp_list_next));
    qemu_spin_lock(&tb_next->jmp_lock);

    /* make sure the destination TB is valid */
    if (tb_next->cflags & CF_INVALID) {
        goto out_unlock_next;
    }
    /* Atomically claim the jump destination slot only if it was NULL */
    old = qatomic_cmpxchg(&tb->jmp_dest[n], (uintptr_t)NULL,
                          (uintptr_t)tb_next);
    if (old) {
        goto out_unlock_next;
    }

    /* patch the native jump address */
    tb_set_jmp_target(tb, n, (uintptr_t)tb_next->tc.ptr);
#ifdef CONFIG_IOS
    tb_ios_set_fast_jump(tb, n, tb_next);
#endif

    /* add in TB jmp list */
    tb->jmp_list_next[n] = tb_next->jmp_list_head;
    tb_next->jmp_list_head = (uintptr_t)tb | n;

    qemu_spin_unlock(&tb_next->jmp_lock);

    qemu_log_mask(CPU_LOG_EXEC, "Linking TBs %p index %d -> %p\n",
                  tb->tc.ptr, n, tb_next->tc.ptr);
    return;

 out_unlock_next:
    qemu_spin_unlock(&tb_next->jmp_lock);
}

static inline bool cpu_handle_halt(CPUState *cpu)
{
#ifndef CONFIG_USER_ONLY
    if (cpu->halted) {
        const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
        bool leave_halt = tcg_ops->cpu_exec_halt(cpu);

        if (!leave_halt) {
            return true;
        }

        cpu->halted = 0;
    }
#endif /* !CONFIG_USER_ONLY */

    return false;
}

static inline void cpu_handle_debug_exception(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
    CPUWatchpoint *wp;

    if (!cpu->watchpoint_hit) {
        QTAILQ_FOREACH(wp, &cpu->watchpoints, entry) {
            wp->flags &= ~BP_WATCHPOINT_HIT;
        }
    }

    if (tcg_ops->debug_excp_handler) {
        tcg_ops->debug_excp_handler(cpu);
    }
}

static inline bool cpu_handle_exception(CPUState *cpu, int *ret)
{
    if (cpu->exception_index < 0) {
#ifndef CONFIG_USER_ONLY
        if (replay_has_exception()
            && cpu->neg.icount_decr.u16.low + cpu->icount_extra == 0) {
            /* Execute just one insn to trigger exception pending in the log */
            cpu->cflags_next_tb = (curr_cflags(cpu) & ~CF_USE_ICOUNT)
                | CF_NOIRQ | 1;
        }
#endif
        return false;
    }

    if (cpu->exception_index >= EXCP_INTERRUPT) {
        /* exit request from the cpu execution loop */
        *ret = cpu->exception_index;
        if (*ret == EXCP_DEBUG) {
            cpu_handle_debug_exception(cpu);
        }
        cpu->exception_index = -1;
        return true;
    }

#if defined(CONFIG_USER_ONLY)
    /*
     * If user mode only, we simulate a fake exception which will be
     * handled outside the cpu execution loop.
     */
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
    if (tcg_ops->fake_user_interrupt) {
        tcg_ops->fake_user_interrupt(cpu);
    }
    *ret = cpu->exception_index;
    cpu->exception_index = -1;
    return true;
#else
    if (replay_exception()) {
        const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

        bql_lock();
        tcg_ops->do_interrupt(cpu);
        bql_unlock();
        cpu->exception_index = -1;

        if (unlikely(cpu->singlestep_enabled)) {
            /*
             * After processing the exception, ensure an EXCP_DEBUG is
             * raised when single-stepping so that GDB doesn't miss the
             * next instruction.
             */
            *ret = EXCP_DEBUG;
            cpu_handle_debug_exception(cpu);
            return true;
        }
    } else if (!replay_has_interrupt()) {
        /* give a chance to iothread in replay mode */
        *ret = EXCP_INTERRUPT;
        return true;
    }
#endif

    return false;
}

void tcg_kick_vcpu_thread(CPUState *cpu)
{
#ifndef CONFIG_USER_ONLY
    /*
     * Ensure cpu_exec will see the reason why the exit request was set.
     * FIXME: this is not always needed.  Other accelerators instead
     * read interrupt_request and set exit_request on demand from the
     * CPU thread; see kvm_arch_pre_run() for example.
     */
    qatomic_store_release(&cpu->exit_request, true);
#endif

    /* Ensure cpu_exec will see the exit request after TCG has exited.  */
    qatomic_store_release(&cpu->neg.icount_decr.u16.high, -1);
}

static inline bool icount_exit_request(CPUState *cpu)
{
    if (!icount_enabled()) {
        return false;
    }
    if (cpu->cflags_next_tb != -1 && !(cpu->cflags_next_tb & CF_USE_ICOUNT)) {
        return false;
    }
    return cpu->neg.icount_decr.u16.low + cpu->icount_extra == 0;
}

static inline bool cpu_handle_interrupt(CPUState *cpu,
                                        TranslationBlock **last_tb)
{
    /*
     * If we have requested custom cflags with CF_NOIRQ we should
     * skip checking here. Any pending interrupts will get picked up
     * by the next TB we execute under normal cflags.
     */
    if (cpu->cflags_next_tb != -1 && cpu->cflags_next_tb & CF_NOIRQ) {
        return false;
    }

    /* Clear the interrupt flag now since we're processing
     * cpu->interrupt_request and cpu->exit_request.
     * Ensure zeroing happens before reading cpu->exit_request or
     * cpu->interrupt_request (see also store-release in
     * tcg_kick_vcpu_thread())
     */
    qatomic_set_mb(&cpu->neg.icount_decr.u16.high, 0);

#ifdef CONFIG_USER_ONLY
    assert(!cpu_test_interrupt(cpu, ~0));
#else
    if (unlikely(cpu_test_interrupt(cpu, ~0))) {
        bql_lock();
        if (cpu_test_interrupt(cpu, CPU_INTERRUPT_DEBUG)) {
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_DEBUG);
            cpu->exception_index = EXCP_DEBUG;
            bql_unlock();
            return true;
        }
        if (replay_mode == REPLAY_MODE_PLAY && !replay_has_interrupt()) {
            /* Do nothing */
        } else if (cpu_test_interrupt(cpu, CPU_INTERRUPT_HALT)) {
            replay_interrupt();
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_HALT);
            cpu->halted = 1;
            cpu->exception_index = EXCP_HLT;
            bql_unlock();
            return true;
        } else {
            const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
            int interrupt_request = cpu->interrupt_request;

            if (cpu_test_interrupt(cpu, CPU_INTERRUPT_RESET)) {
                replay_interrupt();
                tcg_ops->cpu_exec_reset(cpu);
                bql_unlock();
                return true;
            }

            if (unlikely(cpu->singlestep_enabled & SSTEP_NOIRQ)) {
                /* Mask out external interrupts for this step. */
                interrupt_request &= ~CPU_INTERRUPT_SSTEP_MASK;
            }

            /*
             * The target hook has 3 exit conditions:
             * False when the interrupt isn't processed,
             * True when it is, and we should restart on a new TB,
             * and via longjmp via cpu_loop_exit.
             */
            if (tcg_ops->cpu_exec_interrupt(cpu, interrupt_request)) {
                if (!tcg_ops->need_replay_interrupt ||
                    tcg_ops->need_replay_interrupt(interrupt_request)) {
                    replay_interrupt();
                }
                /*
                 * After processing the interrupt, ensure an EXCP_DEBUG is
                 * raised when single-stepping so that GDB doesn't miss the
                 * next instruction.
                 */
                if (unlikely(cpu->singlestep_enabled)) {
                    cpu->exception_index = EXCP_DEBUG;
                    bql_unlock();
                    return true;
                }
                cpu->exception_index = -1;
                *last_tb = NULL;
            }
        }
        if (cpu_test_interrupt(cpu, CPU_INTERRUPT_EXITTB)) {
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_EXITTB);
            /* ensure that no TB jump will be modified as
               the program flow was changed */
            *last_tb = NULL;
        }

        /* If we exit via cpu_loop_exit/longjmp it is reset in cpu_exec */
        bql_unlock();
    }
#endif /* !CONFIG_USER_ONLY */

    /*
     * Finally, check if we need to exit to the main loop.
     * The corresponding store-release is in cpu_exit.
     */
    if (unlikely(qatomic_load_acquire(&cpu->exit_request)) || icount_exit_request(cpu)) {
        if (cpu->exception_index == -1) {
            cpu->exception_index = EXCP_INTERRUPT;
        }
        return true;
    }

    return false;
}

static inline void cpu_loop_exec_tb(CPUState *cpu, TranslationBlock *tb,
                                    vaddr pc, TranslationBlock **last_tb,
                                    int *tb_exit)
{
    trace_exec_tb(tb, pc);
    tb = cpu_tb_exec(cpu, tb, tb_exit);
    if (*tb_exit != TB_EXIT_REQUESTED) {
        *last_tb = tb;
        return;
    }

    *last_tb = NULL;
    if (cpu_loop_exit_requested(cpu)) {
        /* Something asked us to stop executing chained TBs; just
         * continue round the main loop. Whatever requested the exit
         * will also have set something else (eg exit_request or
         * interrupt_request) which will be handled by
         * cpu_handle_interrupt.  cpu_handle_interrupt will also
         * clear cpu->icount_decr.u16.high.
         */
        return;
    }

    /* Instruction counter expired.  */
    assert(icount_enabled());
#ifndef CONFIG_USER_ONLY
    /* Ensure global icount has gone forward */
    icount_update(cpu);
    /* Refill decrementer and continue execution.  */
    int32_t insns_left = MIN(0xffff, cpu->icount_budget);
    cpu->neg.icount_decr.u16.low = insns_left;
    cpu->icount_extra = cpu->icount_budget - insns_left;

    /*
     * If the next tb has more instructions than we have left to
     * execute we need to ensure we find/generate a TB with exactly
     * insns_left instructions in it.
     */
    if (insns_left > 0 && insns_left < tb->icount)  {
        assert(insns_left <= CF_COUNT_MASK);
        assert(cpu->icount_extra == 0);
        cpu->cflags_next_tb = (tb->cflags & ~CF_COUNT_MASK) | insns_left;
    }
#endif
}

/* main execution loop */

static int __attribute__((noinline))
cpu_exec_loop(CPUState *cpu, SyncClocks *sc)
{
    int ret;

    /* if an exception is pending, we execute it here */
    while (!cpu_handle_exception(cpu, &ret)) {
        TranslationBlock *last_tb = NULL;
        int tb_exit = 0;

        while (!cpu_handle_interrupt(cpu, &last_tb)) {
            TranslationBlock *tb;
            bool generated = false;
            TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
            bool exact_cflags;
            s.cflags = cpu->cflags_next_tb;

            /*
             * When requested, use an exact setting for cflags for the next
             * execution.  This is used for icount, precise smc, and stop-
             * after-access watchpoints.  Since this request should never
             * have CF_INVALID set, -1 is a convenient invalid value that
             * does not require tcg headers for cpu_common_reset.
             */
            exact_cflags = s.cflags != -1;
            if (!exact_cflags) {
                s.cflags = curr_cflags(cpu);
            } else {
                cpu->cflags_next_tb = -1;
            }

#ifdef CONFIG_IOS
            if (ios_tcg_nochain_enabled()) {
                s.cflags |= CF_NO_GOTO_TB | CF_NO_GOTO_PTR;
            }
            if (ios_tcg_limit_blocks_enabled() && !exact_cflags) {
                s.cflags = (s.cflags & ~CF_COUNT_MASK) |
                           ios_tcg_insn_limit(cpu);
            }
#endif

            if (check_for_breakpoints(cpu, s.pc, &s.cflags)) {
                break;
            }

            tb = tb_lookup(cpu, s);
            if (tb == NULL) {
                CPUJumpCache *jc;
                uint32_t h;

                mmap_lock();
                tb = tb_gen_code(cpu, s);
                mmap_unlock();
                generated = true;

                /*
                 * We add the TB in the virtual pc hash table
                 * for the fast lookup
                 */
                h = tb_jmp_cache_hash_func(s.pc, s.cs_base);
                jc = cpu->tb_jmp_cache;
                jc->array[h].pc = s.pc;
                qatomic_set(&jc->array[h].tb, tb);
#ifdef CONFIG_IOS
                tb_jc_ios_note_page(s.pc);
#endif
            }

#ifndef CONFIG_USER_ONLY
            /*
             * We don't take care of direct jumps when address mapping
             * changes in system emulation.  So it's not safe to make a
             * direct jump to a TB spanning two pages because the mapping
             * for the second page can change.
             */
            if (tb_page_addr1(tb) != -1) {
                last_tb = NULL;
            }
#endif
            /* See if we can patch the calling TB. */
            if (last_tb) {
#ifdef CONFIG_IOS
                if (unlikely(last_tb->ios_xpage_jmp & (1 << tb_exit))) {
                    tb_ios_xpage_mark(s.pc);
                    tb_add_jump(last_tb, tb_exit, tb);
                    if (qatomic_read(&last_tb->jmp_dest[tb_exit]) ==
                        (uintptr_t)tb) {
                        tb_ios_xpage_record(last_tb, tb_exit, s.pc, tb);
                    }
                } else
#endif
                tb_add_jump(last_tb, tb_exit, tb);
            }

#ifdef CONFIG_IOS
            ios_tcg_log_tb(cpu, &s, tb, generated);
#endif
            cpu_loop_exec_tb(cpu, tb, s.pc, &last_tb, &tb_exit);
#ifdef CONFIG_IOS
            if (ios_tcg_trace_tb_exit(s.pc)) {
                static uint64_t ios_stable_tb_exits;
                uint64_t n = ++ios_stable_tb_exits;

                if (n <= 64 || (n & 0xfffff) == 0) {
                    vaddr current_pc = cpu->cc->get_pc ?
                                       cpu->cc->get_pc(cpu) : 0;

                    fprintf(stderr,
                            "xemu_ios: stable tb exit #%" PRIu64
                            " pc=0x%016" VADDR_PRIx
                            " current_pc=0x%016" VADDR_PRIx
                            " exit=%d exception=%d irq=0x%x"
                            " exit_req=%d cflags_next=0x%x"
                            " can_io=%d icount_low=%u halted=%d\n",
                            n, s.pc, current_pc, tb_exit, cpu->exception_index,
                            qatomic_read(&cpu->interrupt_request),
                            qatomic_read(&cpu->exit_request),
                            cpu->cflags_next_tb,
                            cpu->neg.can_do_io,
                            cpu->neg.icount_decr.u16.low,
                            cpu->halted);
                }
            }
#endif

            /* Try to align the host and virtual clocks
               if the guest is in advance */
            align_clocks(sc, cpu);
        }
    }
    return ret;
}

static int cpu_exec_setjmp(CPUState *cpu, SyncClocks *sc)
{
    /* Prepare setjmp context for exception handling. */
    if (unlikely(sigsetjmp(cpu->jmp_env, 0) != 0)) {
        cpu_exec_longjmp_cleanup(cpu);
    }

    return cpu_exec_loop(cpu, sc);
}

int cpu_exec(CPUState *cpu)
{
    int ret;
    SyncClocks sc = { 0 };

    /* replay_interrupt may need current_cpu */
    current_cpu = cpu;

    if (cpu_handle_halt(cpu)) {
        return EXCP_HALTED;
    }

    RCU_READ_LOCK_GUARD();
    cpu_exec_enter(cpu);

    /*
     * Calculate difference between guest clock and host clock.
     * This delay includes the delay of the last cycle, so
     * what we have to do is sleep until it is 0. As for the
     * advance/delay we gain here, we try to fix it next time.
     */
    init_delay_params(&sc, cpu);

    ret = cpu_exec_setjmp(cpu, &sc);

    cpu_exec_exit(cpu);
    return ret;
}

bool tcg_exec_realizefn(CPUState *cpu, Error **errp)
{
    static bool tcg_target_initialized;

    if (!tcg_target_initialized) {
        /* Check mandatory TCGCPUOps handlers */
        const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
#ifndef CONFIG_USER_ONLY
        assert(tcg_ops->cpu_exec_halt);
        assert(tcg_ops->cpu_exec_interrupt);
        assert(tcg_ops->cpu_exec_reset);
        assert(tcg_ops->pointer_wrap);
#endif /* !CONFIG_USER_ONLY */
        assert(tcg_ops->translate_code);
        assert(tcg_ops->get_tb_cpu_state);
        assert(tcg_ops->mmu_index);
        tcg_ops->initialize();
        tcg_target_initialized = true;
    }

    cpu->tb_jmp_cache = g_new0(CPUJumpCache, 1);
    tlb_init(cpu);
#ifndef CONFIG_USER_ONLY
    tcg_iommu_init_notifier_list(cpu);
#endif /* !CONFIG_USER_ONLY */
    /* qemu_plugin_vcpu_init_hook delayed until cpu_index assigned. */

    return true;
}

/* undo the initializations in reverse order */
void tcg_exec_unrealizefn(CPUState *cpu)
{
#ifndef CONFIG_USER_ONLY
    tcg_iommu_free_notifier_list(cpu);
#endif /* !CONFIG_USER_ONLY */

    tlb_destroy(cpu);
    g_free_rcu(cpu->tb_jmp_cache, rcu);
}

#ifdef CONFIG_IOS
XemuIosExecStats xemu_ios_exec_stats;
bool xemu_ios_exec_stats_on;
unsigned int xemu_ios_guest_flips, xemu_ios_guest_draws;

static const char *xemu_ios_cc_op_name(int op)
{
    /* target/i386 CCOp order (cpu.h); anything else is printed as a number */
    static const char *const names[] = {
        "EFLAGS", "ADCX", "ADOX", "ADCOX",
        "MULB", "MULW", "MULL", "MULQ",
        "ADDB", "ADDW", "ADDL", "ADDQ",
        "ADCB", "ADCW", "ADCL", "ADCQ",
        "SUBB", "SUBW", "SUBL", "SUBQ",
        "SBBB", "SBBW", "SBBL", "SBBQ",
        "LOGICB", "LOGICW", "LOGICL", "LOGICQ",
        "INCB", "INCW", "INCL", "INCQ",
        "DECB", "DECW", "DECL", "DECQ",
        "SHLB", "SHLW", "SHLL", "SHLQ",
        "SARB", "SARW", "SARL", "SARQ",
        "BMILGB", "BMILGW", "BMILGL", "BMILGQ",
        "BLSIB", "BLSIW", "BLSIL", "BLSIQ",
        "POPCNTB", "POPCNTW", "POPCNTL", "POPCNTQ",
        "DYNAMIC",
    };

    return op >= 0 && op < (int)ARRAY_SIZE(names) ? names[op] : NULL;
}

void xemu_ios_exec_stats_report(double seconds)
{
    XemuIosExecStats st = xemu_ios_exec_stats;
    char ops[512];
    size_t n = 0;
    int top[6], ntop = 0;

    memset(&xemu_ios_exec_stats, 0, sizeof(xemu_ios_exec_stats));
    if (seconds <= 0) {
        return;
    }
    /* six most frequent CC_OPs for helper_cc_compute_all */
    for (int k = 0; k < 6; k++) {
        int best = -1;

        for (int op = 0; op < 64; op++) {
            bool used = false;

            for (int j = 0; j < ntop; j++) {
                used |= top[j] == op;
            }
            if (!used && st.cc_all_op[op] &&
                (best < 0 || st.cc_all_op[op] > st.cc_all_op[best])) {
                best = op;
            }
        }
        if (best < 0) {
            break;
        }
        top[ntop++] = best;
    }
    ops[0] = 0;
    for (int j = 0; j < ntop && n < sizeof(ops) - 40; j++) {
        const char *name = xemu_ios_cc_op_name(top[j]);

        if (name) {
            n += snprintf(ops + n, sizeof(ops) - n, " %s=%.0f/s", name,
                          st.cc_all_op[top[j]] / seconds);
        } else {
            n += snprintf(ops + n, sizeof(ops) - n, " op%d=%.0f/s", top[j],
                          st.cc_all_op[top[j]] / seconds);
        }
    }
    fprintf(stderr,
            "xemu_ios: exec: tb_exec=%.0f/s lookup_helper=%.0f/s "
            "(to_epilogue=%.0f/s) tb_lookup=%.0f/s jc_miss=%.0f/s "
            "ht_miss=%.0f/s tlb_flush=%.0f/s jc_flush=%.0f/s jc_scan=%.0f/s "
            "tlb_reset_dirty=%.0f/s (whole tlb %.0f/s) "
            "cc_compute_all=%.0f/s |%s\n",
            st.tb_exec / seconds, st.lookup_helper / seconds,
            st.lookup_helper_miss / seconds, st.tb_lookup / seconds,
            st.jc_miss / seconds, st.ht_miss / seconds, st.tlb_flush / seconds,
            st.jc_flush / seconds, st.jc_scan / seconds,
            st.tlb_reset_dirty / seconds, st.tlb_reset_dirty_all / seconds,
            st.cc_all / seconds, ops);
    fprintf(stderr,
            "xemu_ios: exec: lookups by kind: direct=%.0f/s ret=%.0f/s "
            "indirect=%.0f/s far=%.0f/s other=%.0f/s | tlb_flush_page=%.0f/s "
            "jc_page_clear=%.0f/s jc_page_scan=%.0f/s | cross-page: links=%.0f/s new_pages=%.0f/s "
            "unlink_all=%.0f/s unlinked=%.0f/s checks=%.0f/s kept=%.0f/s | "
            "watch flushes=%.0f/s full flushes: cr3=%.0f/s pge=%.0f/s wp=%.0f/s memory=%.0f/s "
            "paging=%.0f/s a20=%.0f/s other=%.0f/s\n",
            st.lookup_kind[1] / seconds, st.lookup_kind[2] / seconds,
            st.lookup_kind[3] / seconds, st.lookup_kind[4] / seconds,
            st.lookup_kind[0] / seconds, st.tlb_flush_page / seconds,
            st.jc_page_clear / seconds, st.jc_page_scan / seconds,
            st.xpage_links / seconds,
            st.xpage_pages / seconds, st.xpage_unlink_all / seconds,
            st.xpage_unlinked / seconds, st.xpage_checks / seconds,
            st.xpage_kept / seconds, st.tlb_flush_ram_range / seconds,
            st.flush_by[TB_IOS_FLUSH_CR3] / seconds,
            st.flush_by[TB_IOS_FLUSH_PGE] / seconds,
            st.flush_by[TB_IOS_FLUSH_WP] / seconds,
            st.flush_by[TB_IOS_FLUSH_MEMORY] / seconds,
            st.flush_by[TB_IOS_FLUSH_PAGING] / seconds,
            st.flush_by[TB_IOS_FLUSH_A20] / seconds,
            st.flush_by[TB_IOS_FLUSH_OTHER] / seconds);

    /*
     * The TLB is only resized in a full flush, and those are rare here. Read
     * without the TLB lock: a number may be off for one line.
     */
    if (first_cpu) {
        CPUTLB *tlb = &first_cpu->neg.tlb;

        n = snprintf(ops, sizeof(ops), "xemu_ios: exec: tlb: fills=%.0f/s "
                     "victim_hits=%.0f/s |", st.tlb_fill / seconds,
                     st.tlb_victim_hit / seconds);
        for (int i = 0; i < NB_MMU_MODES && n < sizeof(ops) - 64; i++) {
            if (tlb->c.dirty & (1 << i)) {
                n += snprintf(ops + n, sizeof(ops) - n,
                              " mmu%d: size=%zu used=%zu", i,
                              (size_t)(cpu_tlb_fast(first_cpu, i)->mask >>
                                       CPU_TLB_ENTRY_BITS) + 1,
                              tlb->d[i].n_used_entries);
            }
        }
        fprintf(stderr, "%s\n", ops);
    }
}
#endif
