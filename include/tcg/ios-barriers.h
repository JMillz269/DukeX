/*
 * iOS: lighter memory barriers for guest memory accesses
 *
 * x86 keeps loads in order, stores in order, and stores after earlier loads.
 * ARM promises none of that, so translated code has a barrier before every
 * guest load (dmb ishld) and store (dmb ish). QEMU keeps them with one vCPU
 * too, because device threads see guest memory as well.
 *
 * The Xbox has one CPU, and a CPU always sees its own accesses in order. What
 * is left are our device threads:
 *
 * - The guest hands over most work through device registers. Those accesses go
 *   through helpers that have a full barrier and take locks.
 * - Some of it is only in memory: USB descriptors, voice lists. The guest
 *   writes the contents first, then links them. That needs stores in order,
 *   so stores keep a store barrier (dmb ishst).
 * - The guest may read a flag that a device thread wrote last and then the
 *   rest. When a branch depends on the flag, later stores wait for it, but
 *   later loads might not. Loads have no barrier here, so this is a risk: an
 *   old value could be read, rarely. A guest that waits for the flag in a loop
 *   reads the rest after it left the loop, which makes it less likely still.
 *
 * The guest's own fences stay, and locked instructions get a full barrier on
 * both sides, which they only had through their load and store.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCG_IOS_BARRIERS_H
#define TCG_IOS_BARRIERS_H

/*
 * For code translated from now on. Changing it needs all translated code
 * thrown away, or old and new code mix (which is safe, but not what was asked
 * for).
 */
extern bool tcg_ios_light_barriers;

#endif
