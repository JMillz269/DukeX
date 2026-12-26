/*
 * iOS: periodic CPU use per thread, power and thermal state in the log
 *
 * Percentages are of one core, so the total can pass 100%. Threads with the
 * same name are added together. Time spent by a thread that ended during the
 * window is not counted.
 *
 * fast_cores= is the share of that time spent on performance cores. wakeups= is
 * how often a second a thread of the app woke a core, and idle_wakeups= how
 * often that took the chip out of idle; both cost power that no thread's time
 * shows. fast_ghz= and slow_ghz= are the average clocks of the performance and
 * the efficiency cores while the app ran on them, and fast_power= is the part
 * of power= used on performance cores. iOS may run the same work at twice the
 * clock on another day, in half the time and for more power: compare threads'
 * times and power only between runs with similar clocks.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/resource.h>
#include "xemu-ios-cpu-stats.h"

#define MAX_THREADS 256
#define MAX_NAMES 64
#define WINDOW_US (5 * 1000 * 1000)

typedef struct ThreadTime {
    uint64_t id, us;
} ThreadTime;

typedef struct Name {
    char name[64];
    unsigned int threads;
    uint64_t us;
} Name;

static ThreadTime previous[MAX_THREADS];
static unsigned int num_previous;

static uint64_t previous_us(uint64_t id)
{
    for (unsigned int i = 0; i < num_previous; i++) {
        if (previous[i].id == id) {
            return previous[i].us;
        }
    }
    return 0; /* Started during this window */
}

static void add_name(Name *names, unsigned int *count, const char *name,
                     uint64_t us)
{
    unsigned int i;

    for (i = 0; i < *count; i++) {
        if (!strcmp(names[i].name, name)) {
            break;
        }
    }
    if (i == *count) {
        if (i == MAX_NAMES) {
            return;
        }
        g_strlcpy(names[i].name, name, sizeof(names[i].name));
        names[i].threads = 0;
        names[i].us = 0;
        (*count)++;
    }
    names[i].threads++;
    names[i].us += us;
}

static int compare_names(const void *a, const void *b)
{
    const Name *x = a, *y = b;

    return x->us > y->us ? -1 : x->us < y->us;
}

static id process_info(void)
{
    return ((id(*)(Class, SEL))objc_msgSend)(objc_getClass("NSProcessInfo"),
                                             sel_registerName("processInfo"));
}

static const char *thermal_state(void)
{
    static const char * const states[] = {
        "nominal", "fair", "serious", "critical",
    };
    id info = process_info();
    long state = info ? ((long (*)(id, SEL))objc_msgSend)(
                            info, sel_registerName("thermalState"))
                      : -1;

    return state >= 0 && state < ARRAY_SIZE(states) ? states[state] : "unknown";
}

/* Low Power Mode lowers the clocks, so numbers with and without it differ */
static bool low_power_mode(void)
{
    id info = process_info();

    return info && ((bool (*)(id, SEL))objc_msgSend)(
                       info, sel_registerName("isLowPowerModeEnabled"));
}

typedef struct Power {
    uint64_t energy_nj; /* the kernel's estimate for this process */
    uint64_t time, fast_time; /* on all cores, on performance cores */
    uint64_t wakeups, idle_wakeups;
    /* In all and on performance cores */
    uint64_t cycles, fast_cycles, cycles_ns, fast_cycles_ns, fast_energy_nj;
} Power;

static void read_clocks(Power *p)
{
#ifdef RUSAGE_INFO_V6
    /* Not declared in the iOS SDK */
    static int (*pid_rusage)(int pid, int flavor, void *info);
    static mach_timebase_info_data_t timebase;
    struct rusage_info_v6 info;

    if (!timebase.denom) {
        mach_timebase_info(&timebase);
        pid_rusage = dlsym(RTLD_DEFAULT, "proc_pid_rusage");
    }
    if (!pid_rusage || pid_rusage(getpid(), RUSAGE_INFO_V6, &info) != 0) {
        return;
    }
    p->cycles = info.ri_cycles;
    p->fast_cycles = info.ri_pcycles;
    p->cycles_ns = (info.ri_user_time + info.ri_system_time) * timebase.numer /
                   timebase.denom;
    p->fast_cycles_ns = (info.ri_user_ptime + info.ri_system_ptime) *
                        timebase.numer / timebase.denom;
    p->fast_energy_nj = info.ri_penergy_nj;
#endif
}

/* Cycles per nanosecond */
static double clock_ghz(uint64_t cycles, uint64_t ns)
{
    return ns ? (double)cycles / ns : 0;
}

/* Zeros if unavailable */
static Power read_power(void)
{
    Power p = { 0 };
#ifdef __arm64__
    task_power_info_v2_data_t info = { 0 };
    mach_msg_type_number_t count = TASK_POWER_INFO_V2_COUNT;

    if (task_info(mach_task_self(), TASK_POWER_INFO_V2, (task_info_t)&info,
                  &count) == KERN_SUCCESS) {
        p.energy_nj = info.task_energy;
        p.time = info.cpu_energy.total_user + info.cpu_energy.total_system;
        p.fast_time = info.task_ptime;
        p.wakeups = info.cpu_energy.task_interrupt_wakeups;
        p.idle_wakeups = info.cpu_energy.task_platform_idle_wakeups;
    }
    read_clocks(&p);
#endif
    return p;
}

void xemu_ios_cpu_stats_tick(void)
{
    static int64_t window_start;
    static Power window_power;
    int64_t now = g_get_monotonic_time();

    if (window_start && now - window_start < WINDOW_US) {
        return;
    }

    thread_act_array_t threads;
    mach_msg_type_number_t num_threads;
    if (task_threads(mach_task_self(), &threads, &num_threads) !=
        KERN_SUCCESS) {
        return;
    }

    ThreadTime current[MAX_THREADS];
    unsigned int num_current = 0, num_names = 0;
    Name names[MAX_NAMES];
    uint64_t total_us = 0;
    mach_port_t self = mach_thread_self();

    for (unsigned int i = 0; i < num_threads; i++) {
        thread_basic_info_data_t basic;
        thread_identifier_info_data_t identifier;
        thread_extended_info_data_t extended;
        mach_msg_type_number_t basic_count = THREAD_BASIC_INFO_COUNT;
        mach_msg_type_number_t id_count = THREAD_IDENTIFIER_INFO_COUNT;
        mach_msg_type_number_t extended_count = THREAD_EXTENDED_INFO_COUNT;

        if (num_current < MAX_THREADS &&
            thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&basic,
                        &basic_count) == KERN_SUCCESS &&
            thread_info(threads[i], THREAD_IDENTIFIER_INFO,
                        (thread_info_t)&identifier,
                        &id_count) == KERN_SUCCESS) {
            uint64_t us =
                (uint64_t)(basic.user_time.seconds +
                           basic.system_time.seconds) * 1000000 +
                basic.user_time.microseconds + basic.system_time.microseconds;
            const char *name = "unnamed";
            uint64_t before = previous_us(identifier.thread_id);
            uint64_t used = us > before ? us - before : 0;

            if (threads[i] == self) {
                name = "main";
            } else if (thread_info(threads[i], THREAD_EXTENDED_INFO,
                                   (thread_info_t)&extended,
                                   &extended_count) == KERN_SUCCESS &&
                       extended.pth_name[0]) {
                extended.pth_name[sizeof(extended.pth_name) - 1] = '\0';
                name = extended.pth_name;
            }

            current[num_current++] = (ThreadTime) {
                .id = identifier.thread_id,
                .us = us,
            };
            add_name(names, &num_names, name, used);
            total_us += used;
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)threads,
                  num_threads * sizeof(threads[0]));

    Power power = read_power();

    /* The first call only records where counting starts */
    if (window_start) {
        double elapsed = now - window_start;
        GString *line = g_string_new(NULL);

        g_string_printf(
            line, "xemu_ios: cpu: total=%.0f%% thermal=%s low_power=%d",
            total_us * 100.0 / elapsed, thermal_state(), low_power_mode());
        if (power.energy_nj > window_power.energy_nj &&
            window_power.energy_nj) {
            /* Nanojoules per microsecond are milliwatts */
            g_string_append_printf(line, " power=%.2fW",
                                   (power.energy_nj - window_power.energy_nj) /
                                       elapsed / 1000);
        }
        if (power.time > window_power.time) {
            g_string_append_printf(
                line, " fast_cores=%.0f%% wakeups=%.0f/s idle_wakeups=%.0f/s",
                100.0 * (power.fast_time - window_power.fast_time) /
                    (power.time - window_power.time),
                (power.wakeups - window_power.wakeups) * 1e6 / elapsed,
                (power.idle_wakeups - window_power.idle_wakeups) * 1e6 /
                    elapsed);
        }
        if (power.cycles > window_power.cycles && window_power.cycles) {
            uint64_t cycles = power.cycles - window_power.cycles;
            uint64_t fast = power.fast_cycles - window_power.fast_cycles;
            uint64_t ns = power.cycles_ns - window_power.cycles_ns;
            uint64_t fast_ns =
                power.fast_cycles_ns - window_power.fast_cycles_ns;

            g_string_append_printf(
                line, " fast_ghz=%.2f slow_ghz=%.2f fast_power=%.2fW",
                clock_ghz(fast, fast_ns),
                clock_ghz(cycles - fast, ns - fast_ns),
                (power.fast_energy_nj - window_power.fast_energy_nj) / elapsed /
                    1000);
        }

        qsort(names, num_names, sizeof(names[0]), compare_names);
        for (unsigned int i = 0; i < num_names && i < 12; i++) {
            double percent = names[i].us * 100.0 / elapsed;
            if (percent < 0.5) {
                break;
            }
            g_string_append_printf(line, " | %s", names[i].name);
            if (names[i].threads > 1) {
                g_string_append_printf(line, " x%u", names[i].threads);
            }
            g_string_append_printf(line, "=%.1f%%", percent);
        }
        fprintf(stderr, "%s\n", line->str);
        g_string_free(line, TRUE);
    }

    memcpy(previous, current, num_current * sizeof(current[0]));
    num_previous = num_current;
    window_start = now;
    window_power = power;
}
