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

static pthread_mutex_t ios_spin_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ios_spin_cv = PTHREAD_COND_INITIALIZER;
static int ios_spin_waiting;

void xemu_ios_spin_wake(void);
void xemu_ios_spin_wake_gpu_idle(void); /* hw/xbox/nv2a/pfifo.c */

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
 * Called from translated code on every 128th taken short backward branch
 * (loop bodies of 64 bytes or less).  If the whole register file and the
 * lazy flags are identical on several consecutive calls, the guest is only
 * waiting for something external (an interrupt handler updating a counter,
 * another thread, a device), so burning the host core gains nothing.  Sleep
 * a very short time instead.  Guest time is unaffected: the virtual clock
 * follows the host clock, and pending interrupts/exits cut the sleep short.
 */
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
    uint64_t last_check;
    target_ulong regs[CPU_NB_REGS];
    target_ulong cc_dst, cc_src, cc_src2;
    uint32_t cc_op;
    uint32_t eflags;
} IosSpinLoop;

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

void helper_ios_spin_check(CPUX86State *env, target_ulong loop_pc)
{
    static IosSpinLoop loops[16];
    static uint64_t checks, sleeps, idle_sleeps, slept_us, woken, changed;
    static int64_t last_log_us;
    CPUState *cs = env_cpu(env);
    IosSpinLoop *l = &loops[(loop_pc >> 2) % ARRAY_SIZE(loops)];
    int64_t wait_us = 0;

    checks++;
    if (!l->valid || l->pc != loop_pc) {
        l->valid = true;
        l->pc = loop_pc;
        l->idle = ios_is_kernel_idle_loop(cs, loop_pc);
        l->same = 0;
        ios_spin_snapshot(l, env);
    } else if (checks - l->last_check > 64) {
        /* Last seen long ago: start over */
        l->same = 0;
        ios_spin_snapshot(l, env);
    } else if (ios_spin_unchanged(l, env)) {
        l->same++;
    } else {
        l->same = 0;
        changed++;
        ios_spin_snapshot(l, env);
    }
    l->last_check = checks;

    if (l->idle) {
        /* Like HLT: wait for the interrupt (the timer ticks every 1 ms) */
        wait_us = 2000;
    } else if (l->same >= 3) {
        /*
         * Wait 50 us, then double up to ios_spin_max_shift while the loop
         * stays unchanged. An interrupt (qemu_cpu_kick -> xemu_ios_spin_wake)
         * or the GPU going idle ends the wait at once, so a loop waiting on
         * a timer-driven counter sleeps until the tick instead of waking
         * thousands of times a second.
         */
        wait_us = 50 << MIN(l->same - 3, ios_spin_max_shift());
    }

    if (wait_us && !qatomic_read(&cs->exit_request) &&
        !qatomic_read(&cs->interrupt_request)) {
        int64_t t0 = g_get_monotonic_time();
        struct timespec ts = { wait_us / 1000000, (wait_us % 1000000) * 1000 };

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
        sleeps++;
        idle_sleeps += l->idle;
        slept_us += g_get_monotonic_time() - t0;
        if (qatomic_read(&cs->interrupt_request) ||
            qatomic_read(&cs->exit_request)) {
            woken++;
        }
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
            }
            last_log_us = now;
            checks = sleeps = idle_sleeps = slept_us = woken = changed = 0;
        }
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
