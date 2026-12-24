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
 * A frame that follows a flip is about to be presented: returns the time
 * before which it must not be shown (of CACurrentMediaTime, in seconds; 0: show
 * it at once), and the time of the flip for xemu_ios_frame_lock_shown (0:
 * unknown).
 */
double xemu_ios_frame_lock_present(double *flip);

/*
 * A frame reached the screen (times as above; 0: unknown). repeat: the frame
 * was there already, only the controls are new.
 */
void xemu_ios_frame_lock_shown(double flip, double gpu_end, double shown,
                               bool repeat);

/* What to add to the time until the next guest vblank */
int64_t xemu_ios_frame_lock_slew_ns(void);

/* One log line for the time since the last call */
void xemu_ios_frame_lock_log(void);

#endif
