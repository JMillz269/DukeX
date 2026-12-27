/*
 * iOS: log what the game did while one of its frames was late
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_IOS_HITCH_H
#define XEMU_IOS_HITCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "xemu-ios-game-qos.h"
#include "xemu-ios-tcg-profile.h"

struct BlockAcctStats;

/* On the thread itself, as it starts */
void xemu_ios_hitch_register(XemuIosGameThread which);

/*
 * From the emulated CPU's thread: where translated code is, what block a host
 * address in it belongs to, and how to read the guest's memory.
 */
void xemu_ios_hitch_set_cpu(uintptr_t jit_lo, uintptr_t jit_hi,
                            bool (*guest_read)(void *opaque, uint64_t addr,
                                               void *buf, size_t len),
                            bool (*block_at)(uintptr_t host_pc,
                                             XemuIosProfileBlock *block),
                            void *opaque);

/* The hard disk or the DVD drive, by the counters of its accesses */
void xemu_ios_hitch_add_disk(struct BlockAcctStats *stats, bool is_dvd);

/*
 * The emulated CPU slept in the waiting loop at pc. From its thread. regs: eax,
 * ecx, edx, ebx, esp, ebp, esi and edi there.
 */
#define XEMU_IOS_HITCH_REGS 8
void xemu_ios_hitch_slept(uint32_t pc, bool kernel_idle, int64_t us,
                          const uint32_t *regs);

/*
 * Have a look at the threads, while a frame is late. From any other thread.
 * Returns false if there is no room for more.
 */
bool xemu_ios_hitch_sample(void);

/*
 * The guest shows a frame, which was late or not. From the emulated CPU's
 * thread. busy_ns: CPU time of each thread for it.
 */
void xemu_ios_hitch_flip(bool late, int64_t gap_ns, const int64_t *busy_ns);

/* Log the late frames and the disk accesses since the last call */
void xemu_ios_hitch_log(void);

#endif
