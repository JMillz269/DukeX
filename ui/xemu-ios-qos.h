/*
 * Thread priority for background work on iOS.
 *
 * Setting a thread's quality-of-service class to utility lets iOS run it on
 * the efficiency cores, which use much less power than the performance cores.
 * Controlled by XEMU_IOS_LOW_QOS (read each time a thread starts):
 *   0 off (default), 1 shader build threads, 2 shader builds and audio voice
 *   workers.
 */

#ifndef XEMU_IOS_QOS_H
#define XEMU_IOS_QOS_H

typedef enum XemuIosQosKind {
    XEMU_IOS_QOS_SHADER = 1,
    XEMU_IOS_QOS_AUDIO = 2,
} XemuIosQosKind;

#if defined(CONFIG_IOS) && defined(__APPLE__)

#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>

/* Call on the thread itself, as it starts. */
static inline void xemu_ios_thread_qos(XemuIosQosKind kind, const char *name)
{
    const char *env = getenv("XEMU_IOS_LOW_QOS");
    int level = env ? atoi(env) : 0;
    if (level < (int)kind) {
        return;
    }
    int rc = pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    fprintf(stderr, "xemu_ios: qos: %s thread set to utility (%s)\n", name,
            rc == 0 ? "ok" : "failed");
}

#else

static inline void xemu_ios_thread_qos(XemuIosQosKind kind, const char *name)
{
    (void)kind;
    (void)name;
}

#endif

#endif
