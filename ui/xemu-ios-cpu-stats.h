/*
 * iOS: periodic CPU use per thread, power and thermal state in the log
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_IOS_CPU_STATS_H
#define XEMU_IOS_CPU_STATS_H

/* Call often from the main thread; prints a line every five seconds. */
void xemu_ios_cpu_stats_tick(void);

#endif
