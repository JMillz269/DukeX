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
 * The time of the flip that the frame about to be presented follows (of
 * CACurrentMediaTime, in seconds; 0: unknown). Only the first call gets it.
 */
double xemu_ios_frame_lock_take_flip(void);

/* Whether frames are given to iOS a set time after the flip (at 30 fps) */
bool xemu_ios_frame_lock_waits(void);

/*
 * Before giving that frame to iOS (or before drawing it, where both go
 * together): waits until most frames are ready. Returns whether there was still
 * time to wait.
 */
bool xemu_ios_frame_lock_wait(double flip);

/* Whether the GPU had finished with it when that wait was over */
void xemu_ios_frame_lock_ready(double flip, bool ready);

/*
 * Before taking a drawable for that frame: whether to leave it out, so that
 * those after it do not wait in the queue for the screen.
 */
bool xemu_ios_frame_lock_leave_out(double flip);

/* How long it took to get the drawable, and if the GPU was done by then */
void xemu_ios_frame_lock_drawable(double flip, int64_t waited_us, bool ready);

/*
 * A frame reached the screen (times as above; 0: unknown). ready: when iOS had
 * it and the GPU was done with it. repeat: the frame was there already, only
 * the controls are new.
 */
void xemu_ios_frame_lock_shown(double flip, double ready, double shown,
                               bool repeat);

/* What to add to the time until the next guest vblank */
int64_t xemu_ios_frame_lock_slew_ns(void);

/* One log line for the time since the last call */
void xemu_ios_frame_lock_log(void);

#endif
