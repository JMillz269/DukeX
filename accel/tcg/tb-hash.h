/*
 * internal execution defines for qemu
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

#ifndef EXEC_TB_HASH_H
#define EXEC_TB_HASH_H

#include "exec/vaddr.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "qemu/xxhash.h"
#include "tb-jmp-cache.h"

#ifdef CONFIG_SOFTMMU

/* Only the bottom TB_JMP_PAGE_BITS of the jump cache hash bits vary for
   addresses on the same page.  The top bits are the same.  This allows
   TLB invalidation to quickly clear a subset of the hash table.  */
#define TB_JMP_PAGE_BITS (TB_JMP_CACHE_BITS / 2)
#define TB_JMP_PAGE_SIZE (1 << TB_JMP_PAGE_BITS)
#define TB_JMP_ADDR_MASK (TB_JMP_PAGE_SIZE - 1)
#define TB_JMP_PAGE_MASK (TB_JMP_CACHE_SIZE - TB_JMP_PAGE_SIZE)

static inline unsigned int tb_jmp_cache_hash_page(vaddr pc)
{
    vaddr tmp;
    tmp = pc ^ (pc >> (TARGET_PAGE_BITS - TB_JMP_PAGE_BITS));
    return (tmp >> (TARGET_PAGE_BITS - TB_JMP_PAGE_BITS)) & TB_JMP_PAGE_MASK;
}

#ifdef CONFIG_IOS
/*
 * The upstream hash keeps a page's blocks in one 1/128th of the cache so a
 * page flush can clear them quickly, but then a page holds only 128 slots
 * (indexed by the low address bits) shared with every other page of that
 * bucket. Morrowind missed ~800k lookups/s that way (log d5012d0f) with
 * 16K entries. A multiplicative hash spreads blocks over the whole cache;
 * page flushes scan it instead (tb_jmp_cache_clear_pages). Chosen once at
 * startup: XEMU_IOS_JC_HASH=0 keeps the upstream layout.
 *
 * The upper half of cs_base is the x87 state that a block was made for (see
 * x86_tb_state). It is part of the hash: a function called in more than one
 * state would otherwise have all its versions fight for the same entry.
 */
extern bool tb_jmp_cache_ios_mixed;
extern bool tb_ios_inline_lookup;

/*
 * Pages (4K, 32-bit space) that may have jump cache entries, so a flush of
 * a page that never held code skips the scan.
 */
#define TB_JC_IOS_PAGES (1u << 20)
extern unsigned long tb_jc_ios_pages[];

static inline uint32_t tb_jc_ios_page_index(vaddr addr)
{
    return (addr >> TARGET_PAGE_BITS) & (TB_JC_IOS_PAGES - 1);
}

static inline void tb_jc_ios_note_page(vaddr pc)
{
    uint32_t i = tb_jc_ios_page_index(pc);
    unsigned long bit = 1UL << (i % (sizeof(unsigned long) * 8));
    unsigned long *w = &tb_jc_ios_pages[i / (sizeof(unsigned long) * 8)];

    if (!(*w & bit)) {
        *w |= bit;
    }
}
#endif

static inline unsigned int tb_jmp_cache_hash_func(vaddr pc, uint64_t cs_base)
{
    vaddr tmp;
#ifdef CONFIG_IOS
    if (likely(tb_jmp_cache_ios_mixed)) {
        uint32_t x = (uint32_t)pc ^ (uint32_t)((uint64_t)pc >> 32) ^
                     (uint32_t)(cs_base >> 32) << TB_JC_IOS_STATE_SHIFT;

        return (x * TB_JC_IOS_HASH_MUL) >> (32 - TB_JMP_CACHE_BITS);
    }
#endif
    tmp = pc ^ (pc >> (TARGET_PAGE_BITS - TB_JMP_PAGE_BITS));
    return (((tmp >> (TARGET_PAGE_BITS - TB_JMP_PAGE_BITS)) & TB_JMP_PAGE_MASK)
           | (tmp & TB_JMP_ADDR_MASK));
}

#else

/* In user-mode we can get better hashing because we do not have a TLB */
static inline unsigned int tb_jmp_cache_hash_func(vaddr pc, uint64_t cs_base)
{
    return (pc ^ (pc >> TB_JMP_CACHE_BITS)) & (TB_JMP_CACHE_SIZE - 1);
}

#endif /* CONFIG_SOFTMMU */

static inline
uint32_t tb_hash_func(tb_page_addr_t phys_pc, vaddr pc,
                      uint32_t flags, uint64_t flags2, uint32_t cf_mask)
{
    return qemu_xxhash8(phys_pc, pc, flags2, flags, cf_mask);
}

#endif
