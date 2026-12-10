/*
 * Common qemu-thread implementation header file.
 *
 * Copyright Red Hat, Inc. 2018
 *
 * Authors:
 *  Peter Xu <peterx@redhat.com>,
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef QEMU_THREAD_COMMON_H
#define QEMU_THREAD_COMMON_H

#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "trace.h"

#ifdef CONFIG_IOS
/* BQL wait/hold statistics while profiling (qemu-thread-posix.c). */
extern int qemu_ios_bql_stats;
void qemu_ios_bql_stats_setup(void);
void qemu_ios_bql_pre_lock(void);
void qemu_ios_bql_post_lock(const char *file, int line);
void qemu_ios_bql_pre_unlock(void);
#endif

static inline void qemu_mutex_post_init(QemuMutex *mutex)
{
#ifdef CONFIG_DEBUG_MUTEX
    mutex->file = NULL;
    mutex->line = 0;
#endif
    mutex->initialized = true;
}

static inline void qemu_mutex_pre_lock(QemuMutex *mutex,
                                       const char *file, int line)
{
    trace_qemu_mutex_lock(mutex, file, line);
#ifdef CONFIG_IOS
    if (unlikely(qemu_ios_bql_stats) && mutex_is_bql(mutex)) {
        qemu_ios_bql_pre_lock();
    }
#endif
}

static inline void qemu_mutex_post_lock(QemuMutex *mutex,
                                        const char *file, int line)
{
#ifdef CONFIG_DEBUG_MUTEX
    mutex->file = file;
    mutex->line = line;
#endif
    trace_qemu_mutex_locked(mutex, file, line);
    if (mutex_is_bql(mutex)) {
        bql_update_status(true);
#ifdef CONFIG_IOS
        if (unlikely(qemu_ios_bql_stats)) {
            qemu_ios_bql_post_lock(file, line);
        }
#endif
    }
}

static inline void qemu_mutex_pre_unlock(QemuMutex *mutex,
                                         const char *file, int line)
{
#ifdef CONFIG_DEBUG_MUTEX
    mutex->file = NULL;
    mutex->line = 0;
#endif
    trace_qemu_mutex_unlock(mutex, file, line);
    if (mutex_is_bql(mutex)) {
#ifdef CONFIG_IOS
        if (unlikely(qemu_ios_bql_stats)) {
            qemu_ios_bql_pre_unlock();
        }
#endif
        bql_update_status(false);
    }
}

#endif
