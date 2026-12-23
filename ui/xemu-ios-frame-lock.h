/*
 * iOS: keep the guest's refresh in step with the screen's
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_IOS_FRAME_LOCK_H
#define XEMU_IOS_FRAME_LOCK_H

#include <stdbool.h>
#include <stdint.h>

/* XEMU_IOS_FRAME_LOCK=0 turns it off */
bool xemu_ios_frame_lock_enabled(void);

/* The guest shows another buffer. From one thread at a time. */
void xemu_ios_frame_lock_flip(void);

/*
 * A frame reached the screen (times of CACurrentMediaTime, in seconds; 0:
 * unknown). repeat: the frame was there already, only the controls are new.
 */
void xemu_ios_frame_lock_shown(double gpu_end, double shown, bool repeat);

/* What to add to the time until the next guest vblank */
int64_t xemu_ios_frame_lock_slew_ns(void);

/* One log line for the time since the last call */
void xemu_ios_frame_lock_log(void);

#endif
