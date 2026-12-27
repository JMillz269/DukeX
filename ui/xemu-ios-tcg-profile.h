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

typedef struct XemuIosProfileBlock {
    uint64_t pc;     /* guest address it starts at */
    uint32_t offset; /* of the host pc in the block */
    /* Set by the direct translator (tcg/ios-direct.h), 0 in QEMU's blocks */
    uint32_t entry; /* where other direct blocks jump to */
    uint32_t stubs; /* where the code for leaving direct blocks starts */
} XemuIosProfileBlock;

/*
 * Call from the vCPU thread itself. Starts a sampler thread that logs, every
 * five seconds, where the vCPU thread spent its time. jit_lo/jit_hi bound the
 * executable TCG code buffer; guest_pc returns the guest instruction pointer
 * (read without stopping the vCPU, so only roughly right). block_at finds the
 * translated block that a host pc in that buffer belongs to, if any.
 */
void xemu_ios_tcg_profile_start(uintptr_t jit_lo, uintptr_t jit_hi,
                                uint64_t (*guest_pc)(void *opaque),
                                bool (*guest_read)(void *opaque, uint64_t addr,
                                                   void *buf, size_t len),
                                bool (*block_at)(uintptr_t host_pc,
                                                 XemuIosProfileBlock *block),
                                void *opaque);

/*
 * Call from another thread (audio voice workers, the GPU command thread...)
 * to have the same sampler profile it too: host functions only, logged as
 * 'xemu_ios: thread-profile: LABEL'. Does nothing unless profiling is on
 * (XEMU_IOS_TCG_PROFILE=1). Samples start once the vCPU profiler runs.
 */
void xemu_ios_profile_register_thread(const char *label);

/* Call from the app's main thread, so that the profiler can name it */
void xemu_ios_profile_main_thread(void);

/*
 * The rest works without the profiler too. Stops another thread for a moment
 * and reads where it is, with the return addresses that its frame pointers lead
 * to on its stack (lo to hi), XEMU_IOS_PROFILE_FRAMES at most.
 */
#define XEMU_IOS_PROFILE_FRAMES 16
bool xemu_ios_profile_sample(unsigned int mach_port, uintptr_t lo, uintptr_t hi,
                             uintptr_t *pc, uintptr_t *frames,
                             unsigned int *nframes);

/* The nearest symbols of our own library before n addresses, or NULL. Slow. */
void xemu_ios_profile_names(const uintptr_t *pcs, const char **names, int n);

/* Where our own library's code is */
void xemu_ios_profile_own_code(uintptr_t *lo, uintptr_t *hi);

#endif
