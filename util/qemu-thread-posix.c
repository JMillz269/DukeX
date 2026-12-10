/*
 * Wrappers around mutex/cond/thread functions
 *
 * Copyright Red Hat, Inc. 2009
 *
 * Author:
 *  Marcelo Tosatti <mtosatti@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/notify.h"
#include "qemu-thread-common.h"
#include "qemu/tsan.h"
#include "qemu/bitmap.h"

#ifdef CONFIG_PTHREAD_SET_NAME_NP
#include <pthread_np.h>
#endif

static bool name_threads;

#ifdef CONFIG_IOS
/*
 * BQL statistics, only while the CPU profiler is on (XEMU_IOS_TCG_PROFILE=1):
 * who waits for the BQL and how long, who holds it and how long, and which
 * holder was last before each wait.  Tables are only changed while the BQL
 * is held, so they need no lock of their own.
 */
#include <pthread.h>
#include "qemu/timer.h"
#include "qemu/xemu-ios-exec-stats.h"

int qemu_ios_bql_stats;
int xemu_ios_dev_stats_on;
XemuIosIoStat xemu_ios_io_stats[XEMU_IOS_IO_SLOTS];
XemuIosTimerStat xemu_ios_timer_stats[XEMU_IOS_TIMER_SLOTS];
#ifdef PTHREAD_MUTEX_POLICY_FIRSTFIT_NP
static bool qemu_ios_firstfit_mutex(void);
#endif

/* Called when the BQL is created (after the app has set the environment). */
void qemu_ios_bql_stats_setup(void)
{
    const char *v = getenv("XEMU_IOS_TCG_PROFILE");

    qemu_ios_bql_stats = v && v[0] == '1';
    xemu_ios_dev_stats_on = qemu_ios_bql_stats;
#ifdef PTHREAD_MUTEX_POLICY_FIRSTFIT_NP
    fprintf(stderr, "xemu_ios: mutex policy: %s\n",
            qemu_ios_firstfit_mutex() ? "first-fit" : "default (fair-share)");
#else
    fprintf(stderr, "xemu_ios: mutex policy: first-fit not in SDK\n");
#endif
}

typedef struct IosBqlSite {
    const char *file;
    int line;
    char thread[24];
    uint64_t n;
    int64_t total_ns;
    int64_t max_ns;
} IosBqlSite;

#define IOS_BQL_SITES 64
#define IOS_BQL_WAIT_NS 2000 /* a wait longer than this counts as contended */

static IosBqlSite ios_bql_waits[IOS_BQL_SITES];
static IosBqlSite ios_bql_holds[IOS_BQL_SITES];
static IosBqlSite ios_bql_blamed[IOS_BQL_SITES];
/* every acquisition, by thread, whatever the wait (n = acquisitions) */
static IosBqlSite ios_bql_all[IOS_BQL_SITES];
static const char ios_bql_all_file[] = "all";
static unsigned int ios_bql_dropped;

static struct {
    const char *file;
    int line;
    char thread[24];
    int64_t since_ns;
} ios_bql_holder;

static int64_t ios_bql_last_log_ns;
static __thread int64_t ios_bql_lock_start_ns;
static __thread char ios_bql_tname[24];

static const char *ios_bql_thread_name(void)
{
    if (!ios_bql_tname[0]) {
        pthread_getname_np(pthread_self(), ios_bql_tname,
                           sizeof(ios_bql_tname));
        if (!ios_bql_tname[0]) {
            snprintf(ios_bql_tname, sizeof(ios_bql_tname), "%p",
                     (void *)pthread_self());
        }
    }
    return ios_bql_tname;
}

static void ios_bql_add(IosBqlSite *table, const char *file, int line,
                        const char *thread, int64_t ns)
{
    for (int i = 0; i < IOS_BQL_SITES; i++) {
        IosBqlSite *e = &table[i];

        if (!e->file) {
            e->file = file;
            e->line = line;
            g_strlcpy(e->thread, thread, sizeof(e->thread));
        } else if (e->file != file || e->line != line ||
                   strcmp(e->thread, thread)) {
            continue;
        }
        e->n++;
        e->total_ns += ns;
        if (ns > e->max_ns) {
            e->max_ns = ns;
        }
        return;
    }
    ios_bql_dropped++;
}

static int ios_bql_by_total(const void *a, const void *b)
{
    int64_t x = ((const IosBqlSite *)a)->total_ns;
    int64_t y = ((const IosBqlSite *)b)->total_ns;

    return x < y ? 1 : x > y ? -1 : 0;
}

static void ios_bql_report(const char *what, IosBqlSite *table)
{
    char line[2048];
    size_t n;

    qsort(table, IOS_BQL_SITES, sizeof(table[0]), ios_bql_by_total);
    n = snprintf(line, sizeof(line), "xemu_ios: bql %s:", what);
    for (int i = 0; i < 8 && table[i].file && n < sizeof(line) - 160; i++) {
        const char *base = strrchr(table[i].file, '/');

        n += snprintf(line + n, sizeof(line) - n,
                      " %s@%s:%d n=%" PRIu64 " total=%.1fms max=%.2fms",
                      table[i].thread, base ? base + 1 : table[i].file,
                      table[i].line, table[i].n, table[i].total_ns / 1e6,
                      table[i].max_ns / 1e6);
    }
    fprintf(stderr, "%s\n", line);
    memset(table, 0, sizeof(IosBqlSite) * IOS_BQL_SITES);
}

void qemu_ios_bql_pre_lock(void)
{
    ios_bql_lock_start_ns = get_clock();
}

void qemu_ios_bql_post_lock(const char *file, int line)
{
    int64_t now = get_clock();
    const char *thread = ios_bql_thread_name();

    /* Zero after a condition-variable wait: that is not a lock wait. */
    if (ios_bql_lock_start_ns) {
        int64_t waited = now - ios_bql_lock_start_ns;

        ios_bql_lock_start_ns = 0;
        ios_bql_add(ios_bql_all, ios_bql_all_file, 0, thread, waited);
        if (waited >= IOS_BQL_WAIT_NS) {
            ios_bql_add(ios_bql_waits, file, line, thread, waited);
            if (ios_bql_holder.file) {
                ios_bql_add(ios_bql_blamed, ios_bql_holder.file,
                            ios_bql_holder.line, ios_bql_holder.thread,
                            waited);
            }
        }
    }
    ios_bql_holder.file = file;
    ios_bql_holder.line = line;
    g_strlcpy(ios_bql_holder.thread, thread, sizeof(ios_bql_holder.thread));
    ios_bql_holder.since_ns = now;
}

void qemu_ios_bql_pre_unlock(void)
{
    int64_t now = get_clock();

    ios_bql_lock_start_ns = 0;
    if (ios_bql_holder.file) {
        ios_bql_add(ios_bql_holds, ios_bql_holder.file, ios_bql_holder.line,
                    ios_bql_holder.thread, now - ios_bql_holder.since_ns);
    }
    if (now - ios_bql_last_log_ns >= 5 * NANOSECONDS_PER_SECOND) {
        if (ios_bql_last_log_ns) {
            ios_bql_report("waits over 2us (by waiter)", ios_bql_waits);
            ios_bql_report("holds (by holder)", ios_bql_holds);
            ios_bql_report("waits (by last holder)", ios_bql_blamed);
            ios_bql_report("all lock calls incl. uncontended (by thread)",
                           ios_bql_all);
            if (ios_bql_dropped) {
                fprintf(stderr, "xemu_ios: bql: %u samples not recorded "
                        "(site table full)\n", ios_bql_dropped);
                ios_bql_dropped = 0;
            }
        }
        ios_bql_last_log_ns = now;
    }
}
#endif

void qemu_thread_naming(bool enable)
{
    name_threads = enable;

#if !defined CONFIG_PTHREAD_SETNAME_NP_W_TID && \
    !defined CONFIG_PTHREAD_SETNAME_NP_WO_TID && \
    !defined CONFIG_PTHREAD_SET_NAME_NP
    /* This is a debugging option, not fatal */
    if (enable) {
        fprintf(stderr, "qemu: thread naming not supported on this host\n");
    }
#endif
}

static void error_exit(int err, const char *msg)
{
    fprintf(stderr, "qemu: %s: %s\n", msg, strerror(err));
    abort();
}

static inline clockid_t qemu_timedwait_clockid(void)
{
#ifdef CONFIG_PTHREAD_CONDATTR_SETCLOCK
    return CLOCK_MONOTONIC;
#else
    return CLOCK_REALTIME;
#endif
}

static void compute_abs_deadline(struct timespec *ts, int ms)
{
    clock_gettime(qemu_timedwait_clockid(), ts);
    ts->tv_nsec += (ms % 1000) * 1000000;
    ts->tv_sec += ms / 1000;
    if (ts->tv_nsec >= 1000000000) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000;
    }
}

#if defined(CONFIG_IOS) && defined(PTHREAD_MUTEX_POLICY_FIRSTFIT_NP)
/*
 * Darwin mutexes default to a fair-share policy: an unlock hands the mutex
 * to a sleeping waiter, so a thread that re-takes a lock it just released
 * (the vCPU thread does this with the BQL thousands of times a second)
 * goes to sleep behind the waiter every time.  QEMU is written for Linux
 * mutexes, which let the running thread take the lock again.  First-fit
 * gives that behaviour.  XEMU_IOS_FIRSTFIT_MUTEX=1 turns it on.
 */
static bool qemu_ios_firstfit_mutex(void)
{
    const char *v = getenv("XEMU_IOS_FIRSTFIT_MUTEX");

    /* Off by default: no gain measured in Halo 1 (log 25ebe948). */
    return v && v[0] == '1';
}

static void qemu_ios_mutexattr_policy(pthread_mutexattr_t *attr)
{
    if (qemu_ios_firstfit_mutex()) {
        pthread_mutexattr_setpolicy_np(attr, PTHREAD_MUTEX_POLICY_FIRSTFIT_NP);
    }
}
#endif

void qemu_mutex_init(QemuMutex *mutex)
{
    int err;

#if defined(CONFIG_IOS) && defined(PTHREAD_MUTEX_POLICY_FIRSTFIT_NP)
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    qemu_ios_mutexattr_policy(&attr);
    err = pthread_mutex_init(&mutex->lock, &attr);
    pthread_mutexattr_destroy(&attr);
#else
    err = pthread_mutex_init(&mutex->lock, NULL);
#endif
    if (err)
        error_exit(err, __func__);
    qemu_mutex_post_init(mutex);
}

void qemu_mutex_destroy(QemuMutex *mutex)
{
    int err;

    assert(mutex->initialized);
    mutex->initialized = false;
    err = pthread_mutex_destroy(&mutex->lock);
    if (err)
        error_exit(err, __func__);
}

void qemu_mutex_lock_impl(QemuMutex *mutex, const char *file, const int line)
{
    int err;

    assert(mutex->initialized);
    qemu_mutex_pre_lock(mutex, file, line);
    err = pthread_mutex_lock(&mutex->lock);
    if (err)
        error_exit(err, __func__);
    qemu_mutex_post_lock(mutex, file, line);
}

int qemu_mutex_trylock_impl(QemuMutex *mutex, const char *file, const int line)
{
    int err;

    assert(mutex->initialized);
    err = pthread_mutex_trylock(&mutex->lock);
    if (err == 0) {
        qemu_mutex_post_lock(mutex, file, line);
        return 0;
    }
    if (err != EBUSY) {
        error_exit(err, __func__);
    }
    return -EBUSY;
}

void qemu_mutex_unlock_impl(QemuMutex *mutex, const char *file, const int line)
{
    int err;

    assert(mutex->initialized);
    qemu_mutex_pre_unlock(mutex, file, line);
    err = pthread_mutex_unlock(&mutex->lock);
    if (err)
        error_exit(err, __func__);
}

void qemu_rec_mutex_init(QemuRecMutex *mutex)
{
    int err;
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
#if defined(CONFIG_IOS) && defined(PTHREAD_MUTEX_POLICY_FIRSTFIT_NP)
    qemu_ios_mutexattr_policy(&attr);
#endif
    err = pthread_mutex_init(&mutex->m.lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (err) {
        error_exit(err, __func__);
    }
    mutex->m.initialized = true;
}

void qemu_rec_mutex_destroy(QemuRecMutex *mutex)
{
    qemu_mutex_destroy(&mutex->m);
}

void qemu_rec_mutex_lock_impl(QemuRecMutex *mutex, const char *file, int line)
{
    qemu_mutex_lock_impl(&mutex->m, file, line);
}

int qemu_rec_mutex_trylock_impl(QemuRecMutex *mutex, const char *file, int line)
{
    return qemu_mutex_trylock_impl(&mutex->m, file, line);
}

void qemu_rec_mutex_unlock_impl(QemuRecMutex *mutex, const char *file, int line)
{
    qemu_mutex_unlock_impl(&mutex->m, file, line);
}

void qemu_cond_init(QemuCond *cond)
{
    pthread_condattr_t attr;
    int err;

    err = pthread_condattr_init(&attr);
    if (err) {
        error_exit(err, __func__);
    }
#ifdef CONFIG_PTHREAD_CONDATTR_SETCLOCK
    err = pthread_condattr_setclock(&attr, qemu_timedwait_clockid());
    if (err) {
        error_exit(err, __func__);
    }
#endif
    err = pthread_cond_init(&cond->cond, &attr);
    if (err) {
        error_exit(err, __func__);
    }
    err = pthread_condattr_destroy(&attr);
    if (err) {
        error_exit(err, __func__);
    }
    cond->initialized = true;
}

void qemu_cond_destroy(QemuCond *cond)
{
    int err;

    assert(cond->initialized);
    cond->initialized = false;
    err = pthread_cond_destroy(&cond->cond);
    if (err)
        error_exit(err, __func__);
}

void qemu_cond_signal(QemuCond *cond)
{
    int err;

    assert(cond->initialized);
    err = pthread_cond_signal(&cond->cond);
    if (err)
        error_exit(err, __func__);
}

void qemu_cond_broadcast(QemuCond *cond)
{
    int err;

    assert(cond->initialized);
    err = pthread_cond_broadcast(&cond->cond);
    if (err)
        error_exit(err, __func__);
}

void qemu_cond_wait_impl(QemuCond *cond, QemuMutex *mutex, const char *file, const int line)
{
    int err;

    assert(cond->initialized);
    qemu_mutex_pre_unlock(mutex, file, line);
    err = pthread_cond_wait(&cond->cond, &mutex->lock);
    qemu_mutex_post_lock(mutex, file, line);
    if (err)
        error_exit(err, __func__);
}

static bool TSA_NO_TSA
qemu_cond_timedwait_ts(QemuCond *cond, QemuMutex *mutex, struct timespec *ts,
                       const char *file, const int line)
{
    int err;

    assert(cond->initialized);
    trace_qemu_mutex_unlock(mutex, file, line);
    err = pthread_cond_timedwait(&cond->cond, &mutex->lock, ts);
    trace_qemu_mutex_locked(mutex, file, line);
    if (err && err != ETIMEDOUT) {
        error_exit(err, __func__);
    }
    return err != ETIMEDOUT;
}

bool qemu_cond_timedwait_impl(QemuCond *cond, QemuMutex *mutex, int ms,
                              const char *file, const int line)
{
    struct timespec ts;

    compute_abs_deadline(&ts, ms);
    return qemu_cond_timedwait_ts(cond, mutex, &ts, file, line);
}

void qemu_sem_init(QemuSemaphore *sem, int init)
{
    qemu_mutex_init(&sem->mutex);
    qemu_cond_init(&sem->cond);

    if (init < 0) {
        error_exit(EINVAL, __func__);
    }
    sem->count = init;
}

void qemu_sem_destroy(QemuSemaphore *sem)
{
    qemu_cond_destroy(&sem->cond);
    qemu_mutex_destroy(&sem->mutex);
}

void qemu_sem_post(QemuSemaphore *sem)
{
    qemu_mutex_lock(&sem->mutex);
    if (sem->count == UINT_MAX) {
        error_exit(EINVAL, __func__);
    } else {
        sem->count++;
        qemu_cond_signal(&sem->cond);
    }
    qemu_mutex_unlock(&sem->mutex);
}

int qemu_sem_timedwait(QemuSemaphore *sem, int ms)
{
    bool rc = true;
    struct timespec ts;

    compute_abs_deadline(&ts, ms);
    qemu_mutex_lock(&sem->mutex);
    while (sem->count == 0) {
        if (ms == 0) {
            rc = false;
        } else {
            rc = qemu_cond_timedwait_ts(&sem->cond, &sem->mutex, &ts,
                                        __FILE__, __LINE__);
        }
        if (!rc) { /* timeout */
            break;
        }
    }
    if (rc) {
        --sem->count;
    }
    qemu_mutex_unlock(&sem->mutex);
    return (rc ? 0 : -1);
}

void qemu_sem_wait(QemuSemaphore *sem)
{
    qemu_mutex_lock(&sem->mutex);
    while (sem->count == 0) {
        qemu_cond_wait(&sem->cond, &sem->mutex);
    }
    --sem->count;
    qemu_mutex_unlock(&sem->mutex);
}

static __thread NotifierList thread_exit;

/*
 * Note that in this implementation you can register a thread-exit
 * notifier for the main thread, but it will never be called.
 * This is OK because main thread exit can only happen when the
 * entire process is exiting, and the API allows notifiers to not
 * be called on process exit.
 */
void qemu_thread_atexit_add(Notifier *notifier)
{
    notifier_list_add(&thread_exit, notifier);
}

void qemu_thread_atexit_remove(Notifier *notifier)
{
    notifier_remove(notifier);
}

static void qemu_thread_atexit_notify(void *arg)
{
    /*
     * Called when non-main thread exits (via qemu_thread_exit()
     * or by returning from its start routine.)
     */
    notifier_list_notify(&thread_exit, NULL);
}

typedef struct {
    void *(*start_routine)(void *);
    void *arg;
    char *name;
} QemuThreadArgs;

static void *qemu_thread_start(void *args)
{
    QemuThreadArgs *qemu_thread_args = args;
    void *(*start_routine)(void *) = qemu_thread_args->start_routine;
    void *arg = qemu_thread_args->arg;
    void *r;

    /* Attempt to set the threads name; note that this is for debug, so
     * we're not going to fail if we can't set it.
     */
    if (name_threads && qemu_thread_args->name) {
# if defined(CONFIG_PTHREAD_SETNAME_NP_W_TID)
        pthread_setname_np(pthread_self(), qemu_thread_args->name);
# elif defined(CONFIG_PTHREAD_SETNAME_NP_WO_TID)
        pthread_setname_np(qemu_thread_args->name);
# elif defined(CONFIG_PTHREAD_SET_NAME_NP)
        pthread_set_name_np(pthread_self(), qemu_thread_args->name);
# endif
    }
    QEMU_TSAN_ANNOTATE_THREAD_NAME(qemu_thread_args->name);
    g_free(qemu_thread_args->name);
    g_free(qemu_thread_args);

    /*
     * GCC 11 with glibc 2.17 on PowerPC reports
     *
     * qemu-thread-posix.c:540:5: error: ‘__sigsetjmp’ accessing 656 bytes
     *   in a region of size 528 [-Werror=stringop-overflow=]
     * 540 |     pthread_cleanup_push(qemu_thread_atexit_notify, NULL);
     *     |     ^~~~~~~~~~~~~~~~~~~~
     *
     * which is clearly nonsense.
     */
#pragma GCC diagnostic push
#ifndef __clang__
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif

    pthread_cleanup_push(qemu_thread_atexit_notify, NULL);
    r = start_routine(arg);
    pthread_cleanup_pop(1);

#pragma GCC diagnostic pop

    return r;
}

void qemu_thread_create(QemuThread *thread, const char *name,
                       void *(*start_routine)(void*),
                       void *arg, int mode)
{
    sigset_t set, oldset;
    int err;
    pthread_attr_t attr;
    QemuThreadArgs *qemu_thread_args;

    err = pthread_attr_init(&attr);
    if (err) {
        error_exit(err, __func__);
    }

    if (mode == QEMU_THREAD_DETACHED) {
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    }

    /* Leave signal handling to the iothread.  */
    sigfillset(&set);
    /* Blocking the signals can result in undefined behaviour. */
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGFPE);
    sigdelset(&set, SIGILL);
    /* TODO avoid SIGBUS loss on macOS */
    pthread_sigmask(SIG_SETMASK, &set, &oldset);

    qemu_thread_args = g_new0(QemuThreadArgs, 1);
    qemu_thread_args->name = g_strdup(name);
    qemu_thread_args->start_routine = start_routine;
    qemu_thread_args->arg = arg;

    err = pthread_create(&thread->thread, &attr,
                         qemu_thread_start, qemu_thread_args);

    if (err)
        error_exit(err, __func__);

    pthread_sigmask(SIG_SETMASK, &oldset, NULL);

    pthread_attr_destroy(&attr);
}

int qemu_thread_set_affinity(QemuThread *thread, unsigned long *host_cpus,
                             unsigned long nbits)
{
#if defined(CONFIG_PTHREAD_AFFINITY_NP)
    const size_t setsize = CPU_ALLOC_SIZE(nbits);
    unsigned long value;
    cpu_set_t *cpuset;
    int err;

    cpuset = CPU_ALLOC(nbits);
    g_assert(cpuset);

    CPU_ZERO_S(setsize, cpuset);
    value = find_first_bit(host_cpus, nbits);
    while (value < nbits) {
        CPU_SET_S(value, setsize, cpuset);
        value = find_next_bit(host_cpus, nbits, value + 1);
    }

    err = pthread_setaffinity_np(thread->thread, setsize, cpuset);
    CPU_FREE(cpuset);
    return err;
#else
    return -ENOSYS;
#endif
}

int qemu_thread_get_affinity(QemuThread *thread, unsigned long **host_cpus,
                             unsigned long *nbits)
{
#if defined(CONFIG_PTHREAD_AFFINITY_NP)
    unsigned long tmpbits;
    cpu_set_t *cpuset;
    size_t setsize;
    int i, err;

    tmpbits = CPU_SETSIZE;
    while (true) {
        setsize = CPU_ALLOC_SIZE(tmpbits);
        cpuset = CPU_ALLOC(tmpbits);
        g_assert(cpuset);

        err = pthread_getaffinity_np(thread->thread, setsize, cpuset);
        if (err) {
            CPU_FREE(cpuset);
            if (err != -EINVAL) {
                return err;
            }
            tmpbits *= 2;
        } else {
            break;
        }
    }

    /* Convert the result into a proper bitmap. */
    *nbits = tmpbits;
    *host_cpus = bitmap_new(tmpbits);
    for (i = 0; i < tmpbits; i++) {
        if (CPU_ISSET(i, cpuset)) {
            set_bit(i, *host_cpus);
        }
    }
    CPU_FREE(cpuset);
    return 0;
#else
    return -ENOSYS;
#endif
}

void qemu_thread_get_self(QemuThread *thread)
{
    thread->thread = pthread_self();
}

bool qemu_thread_is_self(QemuThread *thread)
{
   return pthread_equal(pthread_self(), thread->thread);
}

void qemu_thread_exit(void *retval)
{
    pthread_exit(retval);
}

void *qemu_thread_join(QemuThread *thread)
{
    int err;
    void *ret;

    err = pthread_join(thread->thread, &ret);
    if (err) {
        error_exit(err, __func__);
    }
    return ret;
}
