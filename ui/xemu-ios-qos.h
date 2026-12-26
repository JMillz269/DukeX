/*
 * Thread priority for background work on iOS.
 *
 * Setting a thread's quality-of-service class to utility lets iOS run it on
 * the efficiency cores, which use much less power than the performance cores.
 * Controlled by XEMU_IOS_LOW_QOS, a bit mask read each time a thread starts:
 *   0 off (default), 1 shader build threads, 2 the APU thread and its voice
 *   workers, 3 both.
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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <unistd.h>

static inline bool xemu_ios_qos_wanted(XemuIosQosKind kind)
{
    const char *env = getenv("XEMU_IOS_LOW_QOS");
    int level = env ? atoi(env) : 0;

    return level & (int)kind;
}

/* Sets the calling thread's own priority. Returns 0 if it worked. */
static inline int xemu_ios_set_low_priority(bool low)
{
    return pthread_set_qos_class_self_np(
        low ? QOS_CLASS_UTILITY : QOS_CLASS_DEFAULT, 0);
}

/*
 * Sleeps @us microseconds, on @kq, a kqueue of the calling thread. iOS lets
 * the ordinary waits of a utility thread end late, by up to four times their
 * length, to wake the device less often. NOTE_CRITICAL exempts this one.
 */
static inline void xemu_ios_sleep_on_time(int kq, int64_t us)
{
    struct kevent ev;

    EV_SET(&ev, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
           NOTE_USECONDS | NOTE_CRITICAL, us, NULL);
    if (kevent(kq, &ev, 1, &ev, 1, NULL) < 1 || (ev.flags & EV_ERROR)) {
        usleep(us);
    }
}

/* Call on the thread itself, as it starts. */
static inline void xemu_ios_thread_qos(XemuIosQosKind kind, const char *name)
{
    if (!xemu_ios_qos_wanted(kind)) {
        return;
    }
    int rc = xemu_ios_set_low_priority(true);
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
