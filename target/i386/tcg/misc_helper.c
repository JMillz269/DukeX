/*
 *  x86 misc helpers
 *
 *  Copyright (c) 2003 Fabrice Bellard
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
#include "qemu/log.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/cputlb.h"
#include "helper-tcg.h"
#include "exec/translation-block.h"

/*
 * NOTE: the translator must set DisasContext.cc_op to CC_OP_EFLAGS
 * after generating a call to a helper that uses this.
 */
void cpu_load_eflags(CPUX86State *env, int eflags, int update_mask)
{
    CC_SRC = eflags & (CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C);
    CC_OP = CC_OP_EFLAGS;
    env->df = 1 - (2 * ((eflags >> 10) & 1));
    env->eflags = (env->eflags & ~update_mask) |
        (eflags & update_mask) | 0x2;
}

void helper_into(CPUX86State *env, int next_eip_addend)
{
    int eflags;

    eflags = cpu_cc_compute_all(env);
    if (eflags & CC_O) {
        raise_interrupt(env, EXCP04_INTO, next_eip_addend);
    }
}

void helper_cpuid(CPUX86State *env)
{
    uint32_t eax, ebx, ecx, edx;

    cpu_svm_check_intercept_param(env, SVM_EXIT_CPUID, 0, GETPC());

    cpu_x86_cpuid(env, (uint32_t)env->regs[R_EAX], (uint32_t)env->regs[R_ECX],
                  &eax, &ebx, &ecx, &edx);
    env->regs[R_EAX] = eax;
    env->regs[R_EBX] = ebx;
    env->regs[R_ECX] = ecx;
    env->regs[R_EDX] = edx;
}

void helper_rdtsc(CPUX86State *env)
{
    uint64_t val;

    if ((env->cr[4] & CR4_TSD_MASK) && ((env->hflags & HF_CPL_MASK) != 0)) {
        raise_exception_ra(env, EXCP0D_GPF, GETPC());
    }
    cpu_svm_check_intercept_param(env, SVM_EXIT_RDTSC, 0, GETPC());

    val = cpu_get_tsc(env) + env->tsc_offset;
    env->regs[R_EAX] = (uint32_t)(val);
    env->regs[R_EDX] = (uint32_t)(val >> 32);
}

G_NORETURN void helper_rdpmc(CPUX86State *env)
{
    if (((env->cr[4] & CR4_PCE_MASK) == 0 ) &&
        ((env->hflags & HF_CPL_MASK) != 0)) {
        raise_exception_ra(env, EXCP0D_GPF, GETPC());
    }
    cpu_svm_check_intercept_param(env, SVM_EXIT_RDPMC, 0, GETPC());

    /* currently unimplemented */
    qemu_log_mask(LOG_UNIMP, "x86: unimplemented rdpmc\n");
    raise_exception_err(env, EXCP06_ILLOP, 0);
}

#ifdef CONFIG_IOS
#include <unistd.h>
#include <pthread.h>
#include "ui/xemu-ios-hitch.h"

static pthread_mutex_t ios_spin_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ios_spin_cv = PTHREAD_COND_INITIALIZER;
static int ios_spin_waiting;

void xemu_ios_spin_wake(void);
void xemu_ios_spin_wake_gpu_idle(void); /* hw/xbox/nv2a/pfifo.c */
extern int xemu_ios_guest_wait_state; /* hw/xbox/nv2a/pfifo.c */
extern unsigned int xemu_ios_guest_wait_answers;
void xemu_ios_guest_is_waiting(void);
extern bool xemu_ios_voice_stopped; /* hw/xbox/mcpx/apu/vp/vp.c */
void xemu_ios_report_stopped_voice(void); /* hw/xbox/mcpx/apu/apu.c */

#ifdef CONFIG_IOS
/*
 * End of a block that continues at a computed address (ret, indirect jump
 * or call, cross-page jump that is not chained). The generic helper reaches
 * the same state through two calls (get_tb_cpu_state, curr_cflags); here it
 * is read inline. Morrowind does ~22M of these a second.
 */
const void *helper_ios_lookup_tb_ptr(CPUX86State *env, uint32_t kind)
{
    uint32_t flags;
    uint64_t cs_base;
    vaddr pc;

    x86_tb_state(env, &pc, &cs_base, &flags);
    return tb_ios_lookup_ptr(env_cpu(env), pc, cs_base, flags, kind);
}
#endif

/* From qemu_cpu_kick(): end a spin-yield wait early. */
void xemu_ios_spin_wake(void)
{
    if (qatomic_read(&ios_spin_waiting)) {
        pthread_mutex_lock(&ios_spin_mu);
        pthread_cond_signal(&ios_spin_cv);
        pthread_mutex_unlock(&ios_spin_mu);
    }
}

static uint64_t ios_spin_gpu_wakes;

/*
 * From the GPU thread when it runs out of work: a guest loop polling for the
 * GPU to finish (which raises no interrupt) gets to see it at once, so the
 * spin wait can be long.
 */
void xemu_ios_spin_wake_gpu_idle(void)
{
    if (qatomic_read(&ios_spin_waiting)) {
        qatomic_inc(&ios_spin_gpu_wakes);
        xemu_ios_spin_wake();
    }
}

/*
 * Longest spin wait, in steps doubling from 50 us. Was 200 us: Fable's idle
 * loop then woke ~2000 times a second and spun ~30% of the emulator thread
 * (log 9f86f61f). XEMU_IOS_SPIN_MAX_US sets it (50-3200).
 */
static int ios_spin_max_shift(void)
{
    static int shift = -1;

    if (shift < 0) {
        const char *v = getenv("XEMU_IOS_SPIN_MAX_US");
        int max_us = v ? atoi(v) : 800;
        shift = 0;
        while (shift < 6 && (50 << (shift + 1)) <= max_us) {
            shift++;
        }
    }
    return shift;
}

bool ios_spin_yield_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_SPIN_YIELD");
        cached = !(v && v[0] == '0');
    }
    return cached;
}

/*
 * The Xbox kernel's idle loop (KiIdleLoop), as in Fable's kernel at
 * 0x80024a96 (log 24004e4f):
 *     sti; nop; nop; cli
 *     cmp [ebp], ebp; je 1f          ; DPC list empty?
 *     mov cl, 2; call ...; call ...  ; drain DPCs
 * 1:  cmp dword [ebx + 0x2c], 0      ; next thread?
 *     je <sti>
 * Taking that branch back means nothing is ready to run until an interrupt:
 * the same as HLT. The bytes are checked at the loop head and at the test.
 */
static bool ios_is_kernel_idle_loop(CPUState *cs, target_ulong pc)
{
    static const uint8_t head[] = { 0xfb, 0x90, 0x90, 0xfa,
                                    0x3b, 0x6d, 0x00, 0x74, 0x0c };
    static const uint8_t test[] = { 0x83, 0x7b, 0x2c, 0x00, 0x74, 0xe5 };
    uint8_t code[0x15 + sizeof(test)];

    return cpu_memory_rw_debug(cs, pc, code, sizeof(code), false) == 0 &&
           memcmp(code, head, sizeof(head)) == 0 &&
           memcmp(code + 0x15, test, sizeof(test)) == 0;
}

/*
 * State per loop (by the branch target): one shared snapshot compared loops
 * against each other. Fable alternates between the kernel idle loop and its
 * own polling loop, so ~94% of checks looked changed and rarely slept.
 */
typedef struct IosSpinLoop {
    target_ulong pc;
    bool valid, idle;
    int same;
    int waits; /* How sure it is that it only waits, for ios_spin_find */
    /* Whether it only waits: see ios_spin_note_end() */
    enum { SPIN_AWAKE, SPIN_WOKEN, SPIN_WENT_ON, SPIN_GONE } after;
    int ends_at_once, ends_later;
    int64_t seen_us; /* When it was last checked since a sleep, or woke up */
    unsigned int unslept; /* Checks without the sleep it did not deserve */
    unsigned int in_a_row; /* Sleeps since something changed */
    bool irq_end; /* An interrupt ended its last sleep */
    bool by_irq;  /* and that changed what the loop waits for */
    /* The renderer was told of this wait; what it had answered before */
    bool told;
    unsigned int answers;
    int64_t answered_us; /* When it was seen to have since, or 0 */
    bool other_wait;     /* The loop went on: not for a visibility report */
    uint64_t last_check;
    target_ulong regs[CPU_NB_REGS];
    target_ulong cc_dst, cc_src, cc_src2;
    uint32_t cc_op;
    uint32_t eflags;
    /* For the log, since its last line */
    unsigned int checks, changed, sleeps;
    unsigned int reg_changed[CPU_NB_REGS + 1]; /* The last one: only flags */
    int64_t slept_us;
} IosSpinLoop;

#define SPIN_SETS 64
#define SPIN_WAYS 4
static IosSpinLoop ios_spin_loops[SPIN_SETS * SPIN_WAYS];

/* Waits that ended with a sleep before a loop counts as one that waits */
#define SPIN_PROVEN 8
/* One that works sleeps at one check in this many, to see if it still does */
#define SPIN_WORKS_EVERY 64
/* Not checked for this long: the loop was left */
#define SPIN_AWAY_US 1000
/*
 * After this many sleeps without a change (about 6 and 45 ms), 128 trips to the
 * next one, and then 8 times that: little to pay for in a wait that long, and a
 * loop that works after all is not held up for as long.
 */
#define SPIN_LONG 8
#define SPIN_VERY_LONG 64
/* Back edges of other loops (in interrupt handlers) before the first own one */
#define SPIN_FIRST_MAX 32
/* Early checks without a sleep before going back to one in 128 */
#define SPIN_EARLY_MAX 8

static bool ios_spin_quick_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_SPIN_QUICK");
        cached = !(v && v[0] == '0');
        fprintf(stderr, "xemu_ios: spin-yield: quick checks %s\n",
                cached ? "on" : "off");
    }
    return cached;
}

/*
 * Registers that stay the same do not tell that a loop only waits: it may call
 * something that does a step of work, or give way to a thread that does. Sleeps
 * hold that up. Morrowind loads that way: at 6 trips between sleeps of 0.7 ms
 * it took 90 s and not 20, and talking to people froze for half a second (logs
 * 833900c0, ed5d43e6).
 *
 * What a loop waits for comes while it sleeps, so its first trip after that
 * is the last or sees something new. With work of its own, it can be any trip.
 */
static void ios_spin_note_end(IosSpinLoop *l, bool at_once)
{
    if (at_once) {
        l->ends_at_once++;
    } else {
        l->ends_later++;
    }
    if (l->ends_at_once + l->ends_later >= 64) {
        l->ends_at_once /= 2;
        l->ends_later /= 2;
    }
    l->waits = l->ends_at_once;
}

static bool ios_spin_waits(const IosSpinLoop *l)
{
    return l->ends_at_once >= SPIN_PROVEN &&
           l->ends_at_once > 4 * l->ends_later;
}

static bool ios_spin_works(const IosSpinLoop *l)
{
    return l->ends_later >= 3 && l->ends_later > l->ends_at_once;
}

/* A loop sleeps once it is unchanged at this many checks in a row */
static int ios_spin_need(const IosSpinLoop *l)
{
    return ios_spin_quick_enabled() && ios_spin_waits(l) ? 2 : 3;
}

/* Worth looking at again within a few trips: it waits */
static bool ios_spin_wants_early(const IosSpinLoop *l)
{
    return l->idle || (ios_spin_waits(l) && l->in_a_row < SPIN_LONG);
}

static void ios_spin_snapshot(IosSpinLoop *l, CPUX86State *env)
{
    memcpy(l->regs, env->regs, sizeof(l->regs));
    l->cc_dst = env->cc_dst;
    l->cc_src = env->cc_src;
    l->cc_src2 = env->cc_src2;
    l->cc_op = env->cc_op;
    l->eflags = env->eflags;
}

static bool ios_spin_unchanged(IosSpinLoop *l, CPUX86State *env)
{
    return memcmp(l->regs, env->regs, sizeof(l->regs)) == 0 &&
           l->cc_dst == env->cc_dst && l->cc_src == env->cc_src &&
           l->cc_src2 == env->cc_src2 && l->cc_op == env->cc_op &&
           l->eflags == env->eflags;
}

static void ios_spin_note_change(IosSpinLoop *l, CPUX86State *env)
{
    bool reg = false;

    l->changed++;
    for (int i = 0; i < CPU_NB_REGS; i++) {
        if (l->regs[i] != env->regs[i]) {
            l->reg_changed[i]++;
            reg = true;
        }
    }
    l->reg_changed[CPU_NB_REGS] += !reg;
}

/*
 * The loop's entry, or the one it may replace (pc differs). Games run many
 * short loops: with one place per hash, others kept pushing out the loop that
 * waits, and what was known about it (1.1 million sleeps in log 1acc6cf0, 227
 * of them by a loop still listed). So a loop that waits goes last.
 */
static IosSpinLoop *ios_spin_find(target_ulong pc)
{
    IosSpinLoop *set = &ios_spin_loops[(pc >> 2) % SPIN_SETS * SPIN_WAYS];
    IosSpinLoop *old = NULL;

    for (int i = 0; i < SPIN_WAYS; i++) {
        IosSpinLoop *l = &set[i];
        if (l->valid && l->pc == pc) {
            return l;
        }
        if (!old || !l->valid ||
            (old->valid &&
             ((l->waits < old->waits) ||
              (l->waits == old->waits &&
               (int64_t)(l->last_check - old->last_check) < 0)))) {
            old = l;
        }
    }
    return old;
}

static void ios_spin_log_code(CPUState *cs, target_ulong pc, const char *what)
{
    uint8_t code[96];
    char line[2 * sizeof(code) + 1];

    if (cpu_memory_rw_debug(cs, pc, code, sizeof(code), false)) {
        return;
    }
    for (int i = 0; i < sizeof(code); i++) {
        snprintf(line + 2 * i, 3, "%02x", code[i]);
    }
    fprintf(stderr, "xemu_ios: spin-yield code: %s 0x%08x: %s\n", what,
            (unsigned int)pc, line);
}

/* The code of a busy loop, once, and of the first function it calls */
static void ios_spin_log_loop_once(CPUState *cs, target_ulong pc)
{
    static target_ulong logged[12];
    static int num_logged;
    uint8_t code[64];

    if (num_logged == ARRAY_SIZE(logged)) {
        return;
    }
    for (int i = 0; i < num_logged; i++) {
        if (logged[i] == pc) {
            return;
        }
    }
    logged[num_logged++] = pc;
    ios_spin_log_code(cs, pc, "loop");
    if (cpu_memory_rw_debug(cs, pc, code, sizeof(code), false)) {
        return;
    }
    for (int i = 0; i + 5 <= sizeof(code); i++) {
        if (code[i] == 0xe8) { /* call rel32, if this is where one starts */
            uint32_t to = pc + i + 5 + ldl_le_p(code + i + 1);
            ios_spin_log_code(cs, to, "calls");
            break;
        }
    }
}

/* The loops checked most since the last line, and what changed in them */
static void ios_spin_log_loops(CPUState *cs)
{
    static const char *const names[] = { "eax", "ecx", "edx", "ebx",
                                         "esp", "ebp", "esi", "edi" };
    g_autoptr(GString) line = g_string_new(NULL);

    for (int top = 0; top < 4; top++) {
        IosSpinLoop *l = NULL;
        for (int i = 0; i < ARRAY_SIZE(ios_spin_loops); i++) {
            if (ios_spin_loops[i].checks > (l ? l->checks : 200)) {
                l = &ios_spin_loops[i];
            }
        }
        if (!l) {
            break;
        }
        g_string_append_printf(line,
                               " | 0x%08x: checks=%u sleeps=%u slept_ms=%d "
                               "changed=%u %s(%d/%d)",
                               (unsigned int)l->pc, l->checks, l->sleeps,
                               (int)(l->slept_us / 1000), l->changed,
                               l->idle           ? "idle" :
                               ios_spin_waits(l) ? "waits" :
                               ios_spin_works(l) ? "works" :
                                                   "unknown",
                               l->ends_at_once, l->ends_later);
        for (int i = 0; i < ARRAY_SIZE(names); i++) {
            if (l->reg_changed[i] > l->changed / 4) {
                g_string_append_printf(line, " %s", names[i]);
            }
        }
        if (l->reg_changed[CPU_NB_REGS] > l->changed / 4) {
            g_string_append(line, " flags");
        }
        ios_spin_log_loop_once(cs, l->pc);
        l->checks = 0; /* Not again in this line */
    }
    if (line->len) {
        fprintf(stderr, "xemu_ios: spin-yield loops:%s\n", line->str);
    }
    for (int i = 0; i < ARRAY_SIZE(ios_spin_loops); i++) {
        IosSpinLoop *l = &ios_spin_loops[i];
        l->checks = l->changed = l->sleeps = 0;
        l->slept_us = 0;
        memset(l->reg_changed, 0, sizeof(l->reg_changed));
    }
}

/*
 * Called from translated code on every 128th taken short backward branch
 * (loop bodies of 64 bytes or less).  If the whole register file and the
 * lazy flags are identical on several consecutive calls, the guest is only
 * waiting for something external (an interrupt handler updating a counter,
 * another thread, a device), so burning the host core gains nothing.  Sleep
 * a very short time instead.  Guest time is unaffected: the virtual clock
 * follows the host clock, and pending interrupts/exits cut the sleep short.
 *
 * Quick checks: Halo 1 waits in a loop that reads a 1 ms tick counter. Each
 * tick changes a register, and at one check in 128 trips it then ran ~500
 * trips before it slept again: 15-17% of a core (logs 5976e7f0, e895f5b5).
 * So once a loop looks unchanged, or has slept often before, the next checks
 * come after 5 and 7 trips in turn. State that is the same at both can not
 * come from an inner loop that repeats every few trips.
 */
void helper_ios_spin_check(CPUX86State *env, target_ulong loop_pc)
{
    static uint64_t checks, sleeps, idle_sleeps, slept_us, woken, changed;
    static int64_t last_log_us;
    static bool early;     /* The last call asked for this one to come early */
    static int early_left; /* How many more may, without a sleep */
    static bool odd;
    static IosSpinLoop *first; /* Slept last: its first trip is to come */
    static int first_left;
    CPUState *cs = env_cpu(env);
    IosSpinLoop *l = ios_spin_find(loop_pc);
    bool is_early = early, is_first = false;
    int64_t wait_us = 0;

    if (first) {
        bool own = l == first && l->valid && l->pc == loop_pc;
        if (!own && first_left-- > 0) {
            env->ios_spin_ctr = 127; /* The next back edge */
            return;
        }
        if (!own) {
            first->after = SPIN_GONE;
        }
        is_first = own;
        first = NULL;
    }
    early = false;
    if (is_early && !is_first &&
        (!l->valid || l->pc != loop_pc || !ios_spin_wants_early(l))) {
        /* Another loop came first, such as one in an interrupt handler */
        goto next;
    }

    checks++;
    bool first_trip = false;
    if (l->valid && l->pc == loop_pc && l->after != SPIN_AWAKE) {
        int64_t now_us = g_get_monotonic_time();
        /* It may be back later with the same registers */
        if (!ios_spin_unchanged(l, env) || now_us - l->seen_us > SPIN_AWAY_US) {
            ios_spin_note_end(l, l->after != SPIN_WENT_ON);
            l->after = SPIN_AWAKE;
        } else {
            first_trip = l->after == SPIN_WOKEN;
            l->after = SPIN_WENT_ON;
            l->seen_us = now_us;
        }
    }
    if (!l->valid || l->pc != loop_pc) {
        memset(l, 0, sizeof(*l));
        l->valid = true;
        l->pc = loop_pc;
        l->idle = ios_is_kernel_idle_loop(cs, loop_pc);
        ios_spin_snapshot(l, env);
    } else if (checks - l->last_check > 64) {
        /* Last seen long ago: start over */
        l->same = l->in_a_row = 0;
        ios_spin_snapshot(l, env);
    } else if (ios_spin_unchanged(l, env)) {
        l->same++;
        if (!is_early || is_first) {
            early_left = SPIN_EARLY_MAX;
        }
    } else {
        l->same = l->in_a_row = 0;
        l->by_irq = l->irq_end;
        changed++;
        ios_spin_note_change(l, env);
        ios_spin_snapshot(l, env);
    }
    l->last_check = checks;
    l->checks++;

    /*
     * Halo sits in its timer loop every frame, and got old results it did not
     * wait for, of whatever its reports were about a frame ago. So see whether
     * the loop goes on after an answer. Only a few trips later: it may be back
     * for the next report with the same registers.
     */
    if (l->answered_us) {
        l->other_wait |= (is_early || is_first) && l->same > 0 &&
                         g_get_monotonic_time() - l->answered_us < 500;
        l->told = false;
        l->answered_us = 0;
    } else if (!l->same) {
        l->told = false;
    }

    int need = ios_spin_need(l);
    if (first_trip) {
        /* See whether one of the next trips is the last */
        early_left = SPIN_EARLY_MAX;
    } else if (l->idle) {
        /* Like HLT: wait for the interrupt (the timer ticks every 1 ms) */
        wait_us = 2000;
    } else if (l->same >= need) {
        /*
         * Wait 50 us, then double up to ios_spin_max_shift while the loop
         * stays unchanged. An interrupt (qemu_cpu_kick -> xemu_ios_spin_wake)
         * or the GPU going idle ends the wait at once, so a loop waiting on
         * a timer-driven counter sleeps until the tick instead of waking
         * thousands of times a second. If an interrupt is what ended the
         * loop's wait the last time, start with the longest wait.
         */
        int shift = l->same - need;
        if (l->by_irq && need == 2) {
            shift = ios_spin_max_shift();
        }
        wait_us = 50 << MIN(shift, ios_spin_max_shift());
        unsigned int every = ios_spin_works(l)             ? SPIN_WORKS_EVERY :
                             l->in_a_row >= SPIN_VERY_LONG ? 8 :
                                                             1;
        if (++l->unslept % every) {
            wait_us = 0;
        }
    }

    /* If the game waits for that, this raises an interrupt to end the wait */
    if (wait_us && unlikely(qatomic_read(&xemu_ios_voice_stopped))) {
        xemu_ios_report_stopped_voice();
    }

    if (wait_us && !qatomic_read(&cs->exit_request) &&
        !qatomic_read(&cs->interrupt_request)) {
        int64_t t0 = g_get_monotonic_time();
        struct timespec ts = { wait_us / 1000000, (wait_us % 1000000) * 1000 };

        /* A sleep did not help, and the renderer asked to be told */
        if (!l->idle && !l->other_wait && l->same > need &&
            qatomic_read(&xemu_ios_guest_wait_state) == 1) {
            if (!l->told) {
                l->told = true;
                l->answers = qatomic_read(&xemu_ios_guest_wait_answers);
            }
            xemu_ios_guest_is_waiting();
        }

        pthread_mutex_lock(&ios_spin_mu);
        qatomic_set(&ios_spin_waiting, 1);
        smp_mb();
        if (!qatomic_read(&cs->exit_request) &&
            !qatomic_read(&cs->interrupt_request)) {
            pthread_cond_timedwait_relative_np(&ios_spin_cv, &ios_spin_mu,
                                               &ts);
        }
        qatomic_set(&ios_spin_waiting, 0);
        pthread_mutex_unlock(&ios_spin_mu);
        t0 = g_get_monotonic_time() - t0;
        sleeps++;
        idle_sleeps += l->idle;
        slept_us += t0;
        l->sleeps++;
        l->slept_us += t0;
        QEMU_BUILD_BUG_ON(sizeof(env->regs) !=
                          XEMU_IOS_HITCH_REGS * sizeof(uint32_t));
        xemu_ios_hitch_slept(l->pc, l->idle, t0, (const uint32_t *)env->regs);
        early_left = SPIN_EARLY_MAX;
        l->irq_end = qatomic_read(&cs->interrupt_request) ||
                     qatomic_read(&cs->exit_request);
        woken += l->irq_end;
        if (!l->idle) {
            l->in_a_row++;
            l->after = SPIN_WOKEN;
            l->seen_us = g_get_monotonic_time();
            first = l;
            first_left = SPIN_FIRST_MAX;
        }
    }
    /* The loop's next trips see the report, and leave if they wait for it */
    if (l->told &&
        qatomic_load_acquire(&xemu_ios_guest_wait_answers) != l->answers) {
        l->answered_us = g_get_monotonic_time();
    }

    if (sleeps) {
        int64_t now = g_get_monotonic_time();
        if (now - last_log_us >= 5 * G_USEC_PER_SEC) {
            if (last_log_us) {
                fprintf(stderr,
                        "xemu_ios: spin-yield: checks=%" PRIu64
                        " sleeps=%" PRIu64 " (kernel_idle=%" PRIu64 ")"
                        " slept_ms=%" PRIu64
                        " woken_by_irq=%" PRIu64 " changed=%" PRIu64
                        " gpu_wakes=%" PRIu64 "\n",
                        checks, sleeps, idle_sleeps, slept_us / 1000, woken,
                        changed, qatomic_xchg(&ios_spin_gpu_wakes, 0));
                ios_spin_log_loops(cs);
            }
            last_log_us = now;
            /* last_check counts in checks: keep the loops' distance to it */
            for (int i = 0; i < ARRAY_SIZE(ios_spin_loops); i++) {
                ios_spin_loops[i].last_check -= checks;
            }
            checks = sleeps = idle_sleeps = slept_us = woken = changed = 0;
        }
    }

    if (first) {
        env->ios_spin_ctr = 127;
        return;
    }
    if (!ios_spin_wants_early(l)) {
        return;
    }
next:
    if (ios_spin_quick_enabled() && early_left > 0) {
        early_left--;
        early = true;
        odd = !odd;
        env->ios_spin_ctr = 128 - (odd ? 5 : 7);
    }
}
#endif

G_NORETURN void helper_pause(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    /* Do gen_eob() tasks before going back to the main loop.  */
    do_end_instruction(env);
    helper_rechecking_single_step(env);

    /* Just let another CPU run.  */
    cs->exception_index = EXCP_INTERRUPT;
    cpu_loop_exit(cs);
}

uint64_t helper_rdpkru(CPUX86State *env, uint32_t ecx)
{
    if ((env->cr[4] & CR4_PKE_MASK) == 0) {
        raise_exception_err_ra(env, EXCP06_ILLOP, 0, GETPC());
    }
    if (ecx != 0) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, GETPC());
    }

    return env->pkru;
}

void helper_wrpkru(CPUX86State *env, uint32_t ecx, uint64_t val)
{
    CPUState *cs = env_cpu(env);

    if ((env->cr[4] & CR4_PKE_MASK) == 0) {
        raise_exception_err_ra(env, EXCP06_ILLOP, 0, GETPC());
    }
    if (ecx != 0 || (val & 0xFFFFFFFF00000000ull)) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, GETPC());
    }

    env->pkru = val;
    tlb_flush(cs);
}

target_ulong HELPER(rdpid)(CPUX86State *env)
{
#if !defined CONFIG_USER_ONLY
    return env->tsc_aux;
#elif defined CONFIG_LINUX && defined CONFIG_GETCPU
    unsigned cpu, node;
    getcpu(&cpu, &node);
    return (node << 12) | (cpu & 0xfff);
#elif defined CONFIG_SCHED_GETCPU
    return sched_getcpu();
#else
    return 0;
#endif
}
