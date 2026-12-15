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
void helper_ios_spin_check(CPUX86State *env)
{
    static struct {
        target_ulong regs[CPU_NB_REGS];
        target_ulong cc_dst, cc_src, cc_src2;
        uint32_t cc_op;
        uint32_t eflags;
    } prev;
    static int same;
    static uint64_t checks, sleeps, slept_us, woken, changed;
    /* Which state differed, per changed check: regs, cc_dst/src/src2/op, flags */
    static uint64_t diff_count[CPU_NB_REGS + 5];
    static bool code_dumped;
    static int64_t last_log_us;
    CPUState *cs = env_cpu(env);

    checks++;
    if (memcmp(prev.regs, env->regs, sizeof(prev.regs)) == 0 &&
        prev.cc_dst == env->cc_dst && prev.cc_src == env->cc_src &&
        prev.cc_src2 == env->cc_src2 && prev.cc_op == env->cc_op &&
        prev.eflags == env->eflags) {
        same++;
    } else {
        for (int i = 0; i < CPU_NB_REGS; i++) {
            diff_count[i] += prev.regs[i] != env->regs[i];
        }
        diff_count[CPU_NB_REGS] += prev.cc_dst != env->cc_dst;
        diff_count[CPU_NB_REGS + 1] += prev.cc_src != env->cc_src;
        diff_count[CPU_NB_REGS + 2] += prev.cc_src2 != env->cc_src2;
        diff_count[CPU_NB_REGS + 3] += prev.cc_op != env->cc_op;
        diff_count[CPU_NB_REGS + 4] += prev.eflags != env->eflags;
        same = 0;
        changed++;
        memcpy(prev.regs, env->regs, sizeof(prev.regs));
        prev.cc_dst = env->cc_dst;
        prev.cc_src = env->cc_src;
        prev.cc_src2 = env->cc_src2;
        prev.cc_op = env->cc_op;
        prev.eflags = env->eflags;
    }

    if (same >= 3 && !qatomic_read(&cs->exit_request) &&
        !qatomic_read(&cs->interrupt_request)) {
        /*
         * Wait 50 us, then double up to ios_spin_max_shift while the loop
         * stays unchanged. An interrupt (qemu_cpu_kick -> xemu_ios_spin_wake)
         * or the GPU going idle ends the wait at once, so a loop waiting on
         * a timer-driven counter sleeps until the tick instead of waking
         * thousands of times a second.
         */
        int shift = MIN(same - 3, ios_spin_max_shift());
        int64_t t0 = g_get_monotonic_time();
        struct timespec ts = { 0, (50 << shift) * 1000 };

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
                        " sleeps=%" PRIu64 " slept_ms=%" PRIu64
                        " woken_by_irq=%" PRIu64 " changed=%" PRIu64
                        " gpu_wakes=%" PRIu64 "\n",
                        checks, sleeps, slept_us / 1000, woken, changed,
                        qatomic_xchg(&ios_spin_gpu_wakes, 0));
            }
            if (last_log_us && changed) {
                /*
                 * Diagnostic: what keeps the loop from looking idle. Fable's
                 * hot block 0x80024a90 (kernel) changed on ~94% of checks in
                 * log b83e450b; dump its code once to see what it does.
                 */
                static const char *const names[] = {
                    "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
                };
                GString *str = g_string_new("xemu_ios: spin-yield changed:");
                for (int i = 0; i < CPU_NB_REGS + 5; i++) {
                    const char *name =
                        i < 8 ? names[i] :
                        i < CPU_NB_REGS ? "r8+" :
                        (const char *[]){ "cc_dst", "cc_src", "cc_src2",
                                          "cc_op", "eflags" }[i - CPU_NB_REGS];
                    if (diff_count[i]) {
                        g_string_append_printf(str, " %s=%" PRIu64 "%%",
                                               name,
                                               diff_count[i] * 100 / changed);
                    }
                }
                g_string_append_printf(str, " eip=%08x", (uint32_t)env->eip);
                fprintf(stderr, "%s\n", str->str);
                g_string_free(str, true);
                if (!code_dumped) {
                    uint8_t code[96];
                    code_dumped = true;
                    if (cpu_memory_rw_debug(cs, 0x80024a60, code,
                                            sizeof(code), false) == 0) {
                        GString *hex = g_string_new(
                            "xemu_ios: spin-yield code 80024a60:");
                        for (int i = 0; i < sizeof(code); i++) {
                            g_string_append_printf(hex, " %02x", code[i]);
                        }
                        fprintf(stderr, "%s\n", hex->str);
                        g_string_free(hex, true);
                    }
                }
            }
            memset(diff_count, 0, sizeof(diff_count));
            last_log_us = now;
            checks = sleeps = slept_us = woken = changed = 0;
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
