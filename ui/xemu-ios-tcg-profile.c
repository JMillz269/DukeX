/*
 * iOS: opt-in sampling profiler for the emulated CPU thread
 *
 * About 500 times a second the sampler stops the vCPU thread for a moment,
 * copies its registers and lets it go. Names are looked up afterwards, because
 * looking them up while the vCPU is stopped could deadlock on a lock it holds.
 *
 * Only symbols the library exports can be named. A function that is not
 * exported is reported under the nearest exported symbol before it, so read
 * the names as "in or near".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/arm/thread_status.h>
#include <pthread.h>
#include "xemu-ios-tcg-profile.h"

#define SAMPLE_US 2000
#define WINDOW_US (5 * 1000 * 1000)
#define MAX_HOST 512
#define MAX_GUEST 1024
#define TOP_HOST 14
#define TOP_GUEST 8

typedef struct HostEntry {
    const void *key; /* symbol name pointer, or image name pointer */
    const char *name;
    unsigned int count;
} HostEntry;

typedef struct GuestEntry {
    uint64_t page;
    unsigned int count;
    bool used;
} GuestEntry;

static mach_port_t vcpu_port;
static uintptr_t jit_lo, jit_hi;
static uint64_t (*guest_pc_fn)(void *);
static void *guest_pc_opaque;

static HostEntry host[MAX_HOST];
static unsigned int host_used;
static GuestEntry guest[MAX_GUEST];
static unsigned int samples, in_jit, unknown, failed;

static void add_host(const void *key, const char *name)
{
    for (unsigned int i = 0; i < host_used; i++) {
        if (host[i].key == key) {
            host[i].count++;
            return;
        }
    }
    if (host_used < MAX_HOST) {
        host[host_used++] = (HostEntry){ key, name, 1 };
    }
}

static void add_guest(uint64_t pc)
{
    uint64_t page = pc >> 12;
    unsigned int i = (page * 0x9E3779B97F4A7C15ULL) >> 54; /* 10 bits */

    for (unsigned int n = 0; n < MAX_GUEST; n++, i = (i + 1) % MAX_GUEST) {
        if (!guest[i].used) {
            guest[i] = (GuestEntry){ page, 1, true };
            return;
        }
        if (guest[i].page == page) {
            guest[i].count++;
            return;
        }
    }
}

static int by_host_count(const void *a, const void *b)
{
    return (int)((const HostEntry *)b)->count - (int)((const HostEntry *)a)->count;
}

static int by_guest_count(const void *a, const void *b)
{
    return (int)((const GuestEntry *)b)->count - (int)((const GuestEntry *)a)->count;
}

static void report(void)
{
    char line[1536];
    size_t n = 0;
    static GuestEntry top_guest[MAX_GUEST];
    unsigned int guest_used = 0;

    if (!samples) {
        return;
    }

    qsort(host, host_used, sizeof(host[0]), by_host_count);
    n += g_snprintf(line + n, sizeof(line) - n,
                    "xemu_ios: tcg-profile: samples=%u jit=%.1f%% unknown=%.1f%% "
                    "failed=%u |", samples, 100.0 * in_jit / samples,
                    100.0 * unknown / samples, failed);
    for (unsigned int i = 0; i < host_used && i < TOP_HOST; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.1f%%",
                        host[i].name, 100.0 * host[i].count / samples);
    }
    fprintf(stderr, "%s\n", line);

    for (unsigned int i = 0; i < MAX_GUEST; i++) {
        if (guest[i].used) {
            top_guest[guest_used++] = guest[i];
        }
    }
    qsort(top_guest, guest_used, sizeof(top_guest[0]), by_guest_count);
    n = g_snprintf(line, sizeof(line), "xemu_ios: tcg-profile: guest 4K pages:");
    for (unsigned int i = 0; i < guest_used && i < TOP_GUEST; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%08" PRIx64 "=%.1f%%",
                        top_guest[i].page << 12,
                        100.0 * top_guest[i].count / samples);
    }
    fprintf(stderr, "%s\n", line);

    memset(host, 0, sizeof(host));
    memset(guest, 0, sizeof(guest));
    host_used = 0;
    samples = in_jit = unknown = failed = 0;
}

static void *sampler_thread(void *opaque)
{
    int64_t window_start = g_get_monotonic_time();

    pthread_setname_np("xemu-tcg-profile");

    for (;;) {
        arm_thread_state64_t state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        bool ok;

        g_usleep(SAMPLE_US);

        /* Stopped for as short a time as possible: no calls in between. */
        ok = thread_suspend(vcpu_port) == KERN_SUCCESS;
        if (ok) {
            ok = thread_get_state(vcpu_port, ARM_THREAD_STATE64,
                                  (thread_state_t)&state,
                                  &count) == KERN_SUCCESS;
            thread_resume(vcpu_port);
        }

        if (!ok) {
            failed++;
        } else {
            uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(state);
            Dl_info info;

            memset(&info, 0, sizeof(info));
            samples++;
            if (pc >= jit_lo && pc < jit_hi) {
                in_jit++;
                add_host(&jit_lo, "JIT");
            } else if (dladdr((void *)pc, &info) && info.dli_sname) {
                add_host(info.dli_sname, info.dli_sname);
            } else if (info.dli_fname) {
                unknown++;
                add_host(info.dli_fname, strrchr(info.dli_fname, '/') ?
                         strrchr(info.dli_fname, '/') + 1 : info.dli_fname);
            } else {
                unknown++;
                add_host(&unknown, "unknown");
            }
            if (guest_pc_fn) {
                add_guest(guest_pc_fn(guest_pc_opaque));
            }
        }

        if (g_get_monotonic_time() - window_start >= WINDOW_US) {
            report();
            window_start = g_get_monotonic_time();
        }
    }

    return NULL;
}

void xemu_ios_tcg_profile_start(uintptr_t lo, uintptr_t hi,
                                uint64_t (*guest_pc)(void *opaque),
                                void *opaque)
{
    pthread_t thread;

    vcpu_port = mach_thread_self();
    jit_lo = lo;
    jit_hi = hi;
    guest_pc_fn = guest_pc;
    guest_pc_opaque = opaque;
    fprintf(stderr, "xemu_ios: tcg-profile: started, jit=0x%" PRIxPTR "-0x%" PRIxPTR "\n",
            lo, hi);
    pthread_create(&thread, NULL, sampler_thread, NULL);
    pthread_detach(thread);
}
