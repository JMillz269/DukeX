/*
 * iOS: run the game's threads at low priority while frames have time to spare
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_IOS_GAME_QOS_H
#define XEMU_IOS_GAME_QOS_H

#include <stdbool.h>
#include <stdint.h>

/* The threads that a frame of the game depends on */
typedef enum XemuIosGameThread {
    XEMU_IOS_GAME_CPU,
    XEMU_IOS_GAME_GPU,
    XEMU_IOS_GAME_THREADS,
} XemuIosGameThread;

/* On the thread itself, as it starts and before it ends */
void xemu_ios_game_qos_register(XemuIosGameThread which);
void xemu_ios_game_qos_unregister(XemuIosGameThread which);

/* The GPU thread is done with a frame and waits for the guest to show it */
void xemu_ios_game_qos_ready(void);

/* The guest shows another buffer. From its CPU thread, right after a vblank. */
void xemu_ios_game_qos_flip(void);

/* Before each vblank, with its time. Times of QEMU_CLOCK_REALTIME. */
void xemu_ios_game_qos_before_vblank(int64_t vblank_ns);

/*
 * After each vblank, with the time of the next one and their distance: when to
 * call xemu_ios_game_qos_check(), or 0. Times of QEMU_CLOCK_REALTIME.
 */
int64_t xemu_ios_game_qos_vblank(int64_t next_ns, int64_t interval_ns);
void xemu_ios_game_qos_check(int64_t next_ns);

/*
 * For games at 30 fps or less: whether a frame was due at a vblank, and whether
 * it has still not come by now.
 */
bool xemu_ios_game_qos_is_due(int64_t vblank_ns);
bool xemu_ios_game_qos_is_late(void);

/* One log line for the time since the last call */
void xemu_ios_game_qos_log(void);

#endif
