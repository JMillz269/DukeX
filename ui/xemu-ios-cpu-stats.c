/*
 * iOS: periodic CPU use per thread, power and thermal state in the log
 *
 * Percentages are of one core, so the total can pass 100%. Threads with the
 * same name are added together. Time spent by a thread that ended during the
 * window is not counted.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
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

static const char *thermal_state(void)
{
    static const char * const states[] = {
        "nominal", "fair", "serious", "critical",
    };
    id info = ((id (*)(Class, SEL))objc_msgSend)(
        objc_getClass("NSProcessInfo"), sel_registerName("processInfo"));
    long state = info ? ((long (*)(id, SEL))objc_msgSend)(
                            info, sel_registerName("thermalState"))
                      : -1;

    return state >= 0 && state < ARRAY_SIZE(states) ? states[state] : "unknown";
}

/* The kernel's energy estimate for this process, or 0 if unavailable */
static uint64_t energy_nj(void)
{
#ifdef __arm64__
    task_power_info_v2_data_t info;
    mach_msg_type_number_t count = TASK_POWER_INFO_V2_COUNT;

    if (task_info(mach_task_self(), TASK_POWER_INFO_V2, (task_info_t)&info,
                  &count) == KERN_SUCCESS) {
        return info.task_energy;
    }
#endif
    return 0;
}

void xemu_ios_cpu_stats_tick(void)
{
    static int64_t window_start;
    static uint64_t window_energy;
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

    uint64_t energy = energy_nj();

    /* The first call only records where counting starts */
    if (window_start) {
        double elapsed = now - window_start;
        GString *line = g_string_new(NULL);

        g_string_printf(line, "xemu_ios: cpu: total=%.0f%% thermal=%s",
                        total_us * 100.0 / elapsed, thermal_state());
        if (energy > window_energy && window_energy) {
            /* Nanojoules per microsecond are milliwatts */
            g_string_append_printf(line, " power=%.2fW",
                                   (energy - window_energy) / elapsed / 1000);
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
    window_energy = energy;
}
