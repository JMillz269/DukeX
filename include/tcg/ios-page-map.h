/*
 * iOS: direct page map for guest memory accesses
 *
 * Two arrays with one pointer-sized slot per 4K page of the guest's 32-bit
 * address space: first the pages that may be read, then those that may be
 * written. A slot holds what to add to a guest address in that page to get
 * the host address, or 0 if the access must take the normal slow path.
 * Translated code indexes them with the page number, so it needs neither the
 * TLB's mask and table pointers nor a tag comparison.
 *
 * accel/tcg/cputlb.c keeps them in step with the main TLB of one MMU index:
 * a slot is non-zero exactly while that TLB holds an entry for the page with
 * none of the slow path flags (device memory, watched memory, clean pages).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCG_IOS_PAGE_MAP_H
#define TCG_IOS_PAGE_MAP_H

#define TCG_IOS_PAGE_MAP_BITS 12
#define TCG_IOS_PAGE_MAP_PAGES (1u << (32 - TCG_IOS_PAGE_MAP_BITS))

/* Byte offset of the slots for writes */
#define TCG_IOS_PAGE_MAP_WRITE_OFS (TCG_IOS_PAGE_MAP_PAGES * sizeof(uintptr_t))
#define TCG_IOS_PAGE_MAP_SIZE (2 * TCG_IOS_PAGE_MAP_WRITE_OFS)

/*
 * The MMU index that is mapped: i386's MMU_KNOSMAP32_IDX, which all Xbox code
 * uses (everything runs in ring 0). Checked in target/i386/tcg/tcg-cpu.c.
 */
#define TCG_IOS_PAGE_MAP_MMU_IDX 5

/* NULL when off. Set before the prologue is generated, then constant. */
extern uintptr_t *tcg_ios_page_map;

/*
 * Whether new translated code uses the map. The same as having one, except
 * while comparing (XEMU_IOS_PAGE_MAP=2, accel/tcg/ios-page-map-test.c).
 */
extern bool tcg_ios_page_map_on;

/*
 * Change that, for the calling vCPU thread's translator. The caller throws
 * away all translated code before any of it runs again.
 */
void tcg_ios_page_map_select(bool on);

#endif
