/*
 * iOS Universal.js JIT bridge helpers.
 *
 * This is intentionally tiny: StikDebug's Universal.js script expects arm64
 * apps to request JIT-region preparation through brk #0xf00d with x16 = 1.
 */
#ifndef TCG_IOS_JIT_H
#define TCG_IOS_JIT_H

#include "qemu/osdep.h"

void xemu_ios_universal_jit_set_enabled(bool enabled);
void xemu_ios_universal_jit_set_alias_backed(bool enabled);
bool xemu_ios_universal_jit_is_enabled(void);
/*
 * Whether code written through the RW view must still be copied into RX
 * memory. Not with the dual-mapped region: both views are the same memory,
 * and flush_idcache_range already syncs the caches for code.
 */
bool xemu_ios_universal_jit_needs_copy(void);
void *xemu_ios_universal_jit_prepare_region(void *addr, size_t size);
bool xemu_ios_universal_jit_copy_code(void *dst, const void *src, size_t size);
bool xemu_ios_universal_jit_probe_split(void *rw_addr, void *rx_addr);

/*
 * The JIT arena: the app asks for it once, as soon as a debugger has
 * attached at startup, long before a game launches. xemu_ios_jit_arena_prepare
 * requests an executable region of at least `size` bytes from the broker,
 * detaches it and maps the writable alias. It is exported for the app and
 * safe to call again (true if the arena is ready and large enough).
 * xemu_ios_jit_arena_take hands the whole arena to the TCG buffer setup.
 */
bool xemu_ios_jit_arena_prepare(size_t size);
bool xemu_ios_jit_arena_ready(void);
bool xemu_ios_jit_arena_take(size_t size, void **rw, void **rx);

/*
 * A second code region for the audio DSP's JIT. The broker detaches after
 * preparing the TCG buffer, so it has to be part of that one allocation.
 */
size_t xemu_ios_dsp_jit_region_wanted(void);
void xemu_ios_dsp_jit_set_region(void *rw, void *rx, size_t size);
bool xemu_ios_dsp_jit_region(void **rw, void **rx, size_t *size);

#endif /* TCG_IOS_JIT_H */
