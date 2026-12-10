/*
 * iOS: opt-in sampling profiler for the emulated CPU thread
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_IOS_TCG_PROFILE_H
#define XEMU_IOS_TCG_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Call from the vCPU thread itself. Starts a sampler thread that logs, every
 * five seconds, where the vCPU thread spent its time. jit_lo/jit_hi bound the
 * executable TCG code buffer; guest_pc returns the guest instruction pointer
 * (read without stopping the vCPU, so only roughly right).
 */
void xemu_ios_tcg_profile_start(uintptr_t jit_lo, uintptr_t jit_hi,
                                uint64_t (*guest_pc)(void *opaque),
                                bool (*guest_read)(void *opaque, uint64_t addr,
                                                   void *buf, size_t len),
                                void *opaque);

/*
 * Call from another thread (audio voice workers, the GPU command thread...)
 * to have the same sampler profile it too: host functions only, logged as
 * 'xemu_ios: thread-profile: LABEL'. Does nothing unless profiling is on
 * (XEMU_IOS_TCG_PROFILE=1). Samples start once the vCPU profiler runs.
 */
void xemu_ios_profile_register_thread(const char *label);

#endif
