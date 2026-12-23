/*
 * iOS: translate x86 blocks straight into ARM64 code
 *
 * TCG turns an x86 instruction into ~15 ARM ones: it keeps the guest's
 * registers in memory, checks every access and every jump on its own, and
 * goes through a target-neutral form. target/i386/tcg/ios-direct.c translates
 * blocks made of common integer and x87 instructions without TCG, and leaves all other
 * blocks to it. Both kinds are ordinary TranslationBlocks: found, linked,
 * interrupted and invalidated the same way.
 *
 * Between direct blocks the guest registers stay in ARM registers. So a direct
 * block has two entries: tc.ptr, which loads them from env, and a fast one for
 * jumps from other direct blocks; and each jump out of it has two places that
 * get patched: a fast jump, and one behind a stub that stores them back to env.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCG_IOS_DIRECT_H
#define TCG_IOS_DIRECT_H

#include "exec/vaddr.h"

struct TranslationBlock;
struct CPUState;

/*
 * XEMU_IOS_DIRECT=1. Set before the vCPU exists, then constant: blocks are
 * then tied to their address (no CF_PCREL), also those from TCG.
 */
extern bool tcg_ios_direct;

/*
 * Whether new blocks are translated directly. The same as tcg_ios_direct,
 * except while comparing (XEMU_IOS_DIRECT=2, accel/tcg/ios-page-map-test.c).
 * Whoever changes it throws away all translated code.
 */
extern bool tcg_ios_direct_on;

/* Where TCG's code returns to the main loop, with x0 = tb | exit */
const void *tcg_ios_tb_ret_addr(void);

/* Before a block is allocated: makes the shared code, once after each flush */
void ios_direct_prepare(struct CPUState *cpu);
/* All translated code is gone */
void ios_direct_flushed(void);

/*
 * Translate the block at @pc, whose bytes are at @host_pc up to the end of the
 * page. Returns the size of the code, or 0 to leave the block to TCG.
 */
int ios_direct_translate(struct CPUState *cpu, struct TranslationBlock *tb,
                         vaddr pc, const void *host_pc, int max_insns);

/*
 * Returns and indirect jumps between direct blocks look up their target here.
 * An entry holds the target's pc and flags, so it is only good while the pc
 * maps to the same code: empty it whenever a jump cache is emptied.
 */
void ios_direct_cache_clear(void);
void ios_direct_cache_remove(const struct TranslationBlock *tb);
void ios_direct_cache_clear_pages(vaddr first, vaddr npages);

/* Block lookup for such a jump that found nothing there (cpu-exec.c) */
struct TranslationBlock *tb_ios_direct_lookup(struct CPUState *cpu, vaddr pc,
                                              uint64_t cs_base, uint32_t flags);
#endif
