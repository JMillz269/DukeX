/*
 * iOS: log what the game did while one of its frames was late
 *
 * Halo 2 stops for ~0.1 s about once in 90 s, and all that the log said was
 * that neither shaders nor the GPU nor a lock had a part in it (a67bd27a). So
 * for each late frame of a game at 30 fps or less, tell:
 * - in which loops the emulated CPU slept, waiting for something, and with
 *   which registers the first and the last time,
 * - how long the hard disk and the DVD drive had something to do,
 * - from when the frame is overdue on, where the threads of the emulated CPU
 *   and GPU are, every 2 ms.
 *
 * In frames that are on time this only adds up a few numbers. Names are looked
 * up on a thread of its own at low priority.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "block/accounting.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include "xemu-ios-hitch.h"

/* Late frames to keep until they are logged, and to log in all */
#define MAX_HITCHES 4
#define MAX_LINES 400
#define MAX_SAMPLES 48
/* Functions of ours to tell on the way to where a thread is */
#define MAX_PATH 4
#define MAX_LOOPS 4
#define MAX_DISKS 2
/* Kinds of samples to log for each thread */
#define TOP_SAMPLES 5
/* Places in the guest to show the code of, once each */
#define MAX_CODE 32
#define CODE_BYTES 32

typedef struct Sample {
    bool waits; /* in the host's kernel, does not want to run */
    uint32_t guest_pc; /* of the translated code that is or called this, or 0 */
    uintptr_t path[MAX_PATH]; /* The innermost first */
    const char *library; /* It is in that one, called by path[0] */
} Sample;

typedef struct DiskUse {
    unsigned int reads, writes, flushes;
    int64_t bytes, busy_ns, longest_ns;
} DiskUse;

typedef struct Disk {
    const void *stats;
    bool is_dvd;
    enum BlockAcctType type; /* BLOCK_ACCT_NONE: nothing to do */
    int64_t start_ns;
    int64_t counted_ns; /* busy_ns has the time up to here */
    DiskUse frame, window; /* since the last flip, the last log line */
} Disk;

typedef struct Loop {
    uint32_t pc;
    bool kernel_idle;
    int64_t us;
    uint32_t first[XEMU_IOS_HITCH_REGS], last[XEMU_IOS_HITCH_REGS];
} Loop;

typedef struct Hitch {
    char when[16];
    int64_t gap_ns, busy_ns[XEMU_IOS_GAME_THREADS], slept_us;
    Loop loops[MAX_LOOPS];
    DiskUse disks[MAX_DISKS];
    bool disk_active[MAX_DISKS]; /* still, when the frame was shown */
    Sample samples[XEMU_IOS_GAME_THREADS][MAX_SAMPLES];
    unsigned int num_samples;
} Hitch;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;

    struct {
        mach_port_t port;
        uintptr_t stack_lo, stack_hi;
    } threads[XEMU_IOS_GAME_THREADS];
    uintptr_t jit_lo, jit_hi, own_lo, own_hi;
    bool (*guest_read)(void *, uint64_t, void *, size_t);
    bool (*block_at)(uintptr_t, XemuIosProfileBlock *);
    void *cpu;

    Disk disks[MAX_DISKS];
    int num_disks;

    /* The frame that is to come. Its loops belong to the CPU's thread. */
    Loop loops[MAX_LOOPS];
    int64_t slept_us;
    Sample samples[XEMU_IOS_GAME_THREADS][MAX_SAMPLES];
    unsigned int num_samples;

    Hitch hitches[MAX_HITCHES];
    unsigned int num_hitches;
    bool print; /* The thread that logs them has work */
} state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
};

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

/* The disks */

static Disk *find_disk(const void *stats)
{
    for (int i = 0; i < state.num_disks; i++) {
        if (state.disks[i].stats == stats) {
            return &state.disks[i];
        }
    }
    return NULL;
}

static void count_busy(Disk *d, int64_t now)
{
    if (d->type != BLOCK_ACCT_NONE) {
        d->frame.busy_ns += now - d->counted_ns;
        d->window.busy_ns += now - d->counted_ns;
        d->counted_ns = now;
    }
}

static void end_access(Disk *d, int64_t now)
{
    if (d->type != BLOCK_ACCT_NONE) {
        count_busy(d, now);
        d->frame.longest_ns = MAX(d->frame.longest_ns, now - d->start_ns);
        d->window.longest_ns = MAX(d->window.longest_ns, now - d->start_ns);
        d->type = BLOCK_ACCT_NONE;
    }
}

static void start_access(Disk *d, enum BlockAcctType type, int64_t bytes,
                         int64_t now)
{
    DiskUse *uses[] = { &d->frame, &d->window };

    for (int i = 0; i < ARRAY_SIZE(uses); i++) {
        uses[i]->reads += type == BLOCK_ACCT_READ;
        uses[i]->writes += type == BLOCK_ACCT_WRITE;
        uses[i]->flushes += type == BLOCK_ACCT_FLUSH;
        uses[i]->bytes += bytes;
    }
    d->type = type;
    d->start_ns = d->counted_ns = now;
}

/* A drive does one thing at a time */
static void on_disk_access(struct BlockAcctStats *stats,
                           enum BlockAcctType type, int64_t bytes)
{
    int64_t now = now_ns();

    pthread_mutex_lock(&state.lock);
    Disk *d = find_disk(stats);
    if (d) {
        end_access(d, now);
        if (type != BLOCK_ACCT_NONE) {
            start_access(d, type, bytes, now);
        }
    }
    pthread_mutex_unlock(&state.lock);
}

void xemu_ios_hitch_add_disk(struct BlockAcctStats *stats, bool is_dvd)
{
    pthread_mutex_lock(&state.lock);
    if (state.num_disks < MAX_DISKS && !find_disk(stats)) {
        state.disks[state.num_disks++] =
            (Disk){ .stats = stats, .is_dvd = is_dvd };
    }
    pthread_mutex_unlock(&state.lock);
    xemu_ios_block_acct_hook = on_disk_access;
}

/* The threads */

void xemu_ios_hitch_register(XemuIosGameThread which)
{
    uintptr_t hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());

    pthread_mutex_lock(&state.lock);
    if (!state.own_hi) {
        xemu_ios_profile_own_code(&state.own_lo, &state.own_hi);
    }
    state.threads[which].port = pthread_mach_thread_np(pthread_self());
    state.threads[which].stack_hi = hi;
    state.threads[which].stack_lo =
        hi - pthread_get_stacksize_np(pthread_self());
    pthread_mutex_unlock(&state.lock);
}

/* From the thread's return addresses, up to the translated code */
static void note_path(Sample *s, uintptr_t pc, const uintptr_t *frames,
                      unsigned int num_frames)
{
    unsigned int n = 0;
    bool first = true;

    for (int i = -1; i < (int)num_frames; i++) {
        /* A return address may be the start of the next function */
        uintptr_t at = i < 0 ? pc : frames[i] - 1;

        if (at >= state.jit_lo && at < state.jit_hi) {
            XemuIosProfileBlock block;
            if (state.block_at && state.block_at(at, &block)) {
                s->guest_pc = block.pc;
            } else if (first) {
                s->library = "translated code";
            }
            break;
        }
        if (at >= state.own_lo && at < state.own_hi) {
            if (n < MAX_PATH && (!n || s->path[n - 1] != at)) {
                s->path[n++] = at;
            }
        } else if (first) {
            Dl_info info;
            s->library = "?";
            if (dladdr((void *)at, &info) && info.dli_fname) {
                const char *base = strrchr(info.dli_fname, '/');
                s->library = base ? base + 1 : info.dli_fname;
            }
        }
        first = false;
    }
}

bool xemu_ios_hitch_sample(void)
{
    pthread_mutex_lock(&state.lock);
    bool room =
        state.num_samples < MAX_SAMPLES && state.num_hitches < MAX_HITCHES;
    for (int i = 0; room && i < XEMU_IOS_GAME_THREADS; i++) {
        Sample *s = &state.samples[i][state.num_samples];
        mach_port_t port = state.threads[i].port;
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        uintptr_t pc, frames[XEMU_IOS_PROFILE_FRAMES];
        unsigned int num_frames;

        *s = (Sample){ 0 };
        if (!port) {
            continue;
        }
        s->waits = thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&info,
                               &count) == KERN_SUCCESS &&
                   info.run_state != TH_STATE_RUNNING;
        if (xemu_ios_profile_sample(port, state.threads[i].stack_lo,
                                    state.threads[i].stack_hi, &pc, frames,
                                    &num_frames)) {
            note_path(s, pc, frames, num_frames);
        }
    }
    state.num_samples += room;
    pthread_mutex_unlock(&state.lock);
    return room;
}

void xemu_ios_hitch_slept(uint32_t pc, bool kernel_idle, int64_t us,
                          const uint32_t *regs)
{
    state.slept_us += us;
    for (int i = 0; i < MAX_LOOPS; i++) {
        Loop *l = &state.loops[i];
        if (!l->us) {
            l->pc = pc;
            l->kernel_idle = kernel_idle;
            memcpy(l->first, regs, sizeof(l->first));
        } else if (l->pc != pc) {
            continue;
        }
        l->us += us;
        memcpy(l->last, regs, sizeof(l->last));
        break;
    }
}

void xemu_ios_hitch_flip(bool late, int64_t gap_ns, const int64_t *busy_ns)
{
    int64_t now = now_ns();

    pthread_mutex_lock(&state.lock);
    Hitch *h = late && state.num_hitches < MAX_HITCHES ?
                   &state.hitches[state.num_hitches++] :
                   NULL;
    if (h) {
        time_t t = time(NULL);
        struct tm tm;
        h->when[0] = 0;
        if (localtime_r(&t, &tm)) {
            strftime(h->when, sizeof(h->when), "%H:%M:%S", &tm);
        }
        h->gap_ns = gap_ns;
        h->slept_us = state.slept_us;
        h->num_samples = state.num_samples;
        memcpy(h->busy_ns, busy_ns, sizeof(h->busy_ns));
        memcpy(h->loops, state.loops, sizeof(h->loops));
        memcpy(h->samples, state.samples, sizeof(h->samples));
    }
    for (int i = 0; i < state.num_disks; i++) {
        Disk *d = &state.disks[i];
        count_busy(d, now);
        if (h) {
            h->disks[i] = d->frame;
            h->disk_active[i] = d->type != BLOCK_ACCT_NONE;
        }
        d->frame = (DiskUse){ 0 };
    }
    state.num_samples = 0;
    pthread_mutex_unlock(&state.lock);

    state.slept_us = 0;
    memset(state.loops, 0, sizeof(state.loops));
}

/* The log */

static bool same_sample(const Sample *a, const Sample *b)
{
    return a->waits == b->waits && a->guest_pc == b->guest_pc &&
           a->library == b->library &&
           !memcmp(a->path, b->path, sizeof(a->path));
}

static void append_disk(GString *line, const DiskUse *u, bool is_dvd)
{
    g_string_append_printf(line, " | %s", is_dvd ? "dvd" : "hdd");
    if (u->reads) {
        g_string_append_printf(line, " reads=%u", u->reads);
    }
    if (u->writes) {
        g_string_append_printf(line, " writes=%u", u->writes);
    }
    if (u->flushes) {
        g_string_append_printf(line, " flushes=%u", u->flushes);
    }
    if (u->bytes) {
        g_string_append_printf(line, " %" PRId64 "KiB", u->bytes / 1024);
    }
    g_string_append_printf(line, " busy=%.1fms longest=%.1fms",
                           u->busy_ns / 1e6, u->longest_ns / 1e6);
}

static void append_samples(GString *line, const Sample *samples,
                           unsigned int num)
{
    g_autofree bool *done = g_new0(bool, num);

    for (int top = 0; top < TOP_SAMPLES; top++) {
        unsigned int best = 0, most = 0;
        for (unsigned int i = 0; i < num; i++) {
            unsigned int same = 0;
            for (unsigned int j = i; !done[i] && j < num; j++) {
                same += same_sample(&samples[i], &samples[j]);
            }
            if (same > most) {
                most = same;
                best = i;
            }
        }
        if (!most) {
            return;
        }

        const Sample *s = &samples[best];
        const char *names[MAX_PATH];
        int n = 0;
        while (n < MAX_PATH && s->path[n]) {
            n++;
        }
        if (n) {
            xemu_ios_profile_names(s->path, names, n);
        }
        g_string_append_printf(line, "%s %ux %s", top ? "," : "", most,
                               s->waits ? "waits" : "runs");
        if (s->library) {
            g_string_append_printf(line, " %s", s->library);
        }
        for (int i = 0; i < n; i++) {
            /* The link register is often in the innermost function again */
            if (!i || !names[i] || names[i] != names[i - 1]) {
                g_string_append_printf(line, " < %s",
                                       names[i] ? names[i] : "?");
            }
        }
        if (s->guest_pc) {
            g_string_append_printf(line, " < guest 0x%08x", s->guest_pc);
        }
        for (unsigned int i = best; i < num; i++) {
            done[i] |= same_sample(&samples[i], s);
        }
    }
}

/* So that a place in the guest means something without the game at hand */
static void log_code(uint32_t pc)
{
    static uint32_t logged[MAX_CODE];
    static int num_logged;
    uint8_t code[CODE_BYTES];

    for (int i = 0; i < num_logged; i++) {
        if (logged[i] == pc) {
            return;
        }
    }
    if (!pc || num_logged == MAX_CODE || !state.guest_read ||
        !state.guest_read(state.cpu, pc, code, sizeof(code))) {
        return;
    }
    logged[num_logged++] = pc;
    g_autoptr(GString) line = g_string_new(NULL);
    for (int i = 0; i < sizeof(code); i++) {
        g_string_append_printf(line, " %02x", code[i]);
    }
    fprintf(stderr, "xemu_ios: hitch: code at 0x%08x:%s\n", pc, line->str);
}

/* What it compares is mostly in the first three, or changes */
static void append_loop(GString *line, const Loop *l)
{
    static const char *const names[XEMU_IOS_HITCH_REGS] = {
        "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
    };

    g_string_append_printf(line, " 0x%08x%s %.1fms (", l->pc,
                           l->kernel_idle ? " (idle)" : "", l->us / 1e3);
    for (int i = 0; i < XEMU_IOS_HITCH_REGS; i++) {
        if (i < 3 || l->first[i] != l->last[i]) {
            g_string_append_printf(line, "%s%s=%x", i ? " " : "", names[i],
                                   l->first[i]);
        }
        if (l->first[i] != l->last[i]) {
            g_string_append_printf(line, "..%x", l->last[i]);
        }
    }
    g_string_append_c(line, ')');
}

static void log_hitch(const Hitch *h, const Disk *disks, int num_disks)
{
    static const char *const names[] = { "cpu", "gpu" };
    g_autoptr(GString) line = g_string_new(NULL);

    g_string_append_printf(
        line, "xemu_ios: hitch: %s %.1fms: cpu=%.1fms gpu=%.1fms slept=%.1fms",
        h->when, h->gap_ns / 1e6, h->busy_ns[XEMU_IOS_GAME_CPU] / 1e6,
        h->busy_ns[XEMU_IOS_GAME_GPU] / 1e6, h->slept_us / 1e3);
    for (int i = 0; i < MAX_LOOPS && h->loops[i].us; i++) {
        g_string_append(line, i ? "," : " in");
        append_loop(line, &h->loops[i]);
    }
    for (int i = 0; i < num_disks; i++) {
        const DiskUse *u = &h->disks[i];
        if (u->busy_ns || u->reads || u->writes || u->flushes) {
            append_disk(line, u, disks[i].is_dvd);
            g_string_append(line, h->disk_active[i] ? " goes on" : "");
        }
    }
    for (int i = 0; h->num_samples && i < ARRAY_SIZE(names); i++) {
        g_string_append_printf(line, " | %s, %u looks:", names[i],
                               h->num_samples);
        append_samples(line, h->samples[i], h->num_samples);
    }
    fprintf(stderr, "%s\n", line->str);

    for (int i = 0; i < MAX_LOOPS && h->loops[i].us; i++) {
        log_code(h->loops[i].pc);
    }
    for (int i = 0; i < h->num_samples; i++) {
        log_code(h->samples[XEMU_IOS_GAME_CPU][i].guest_pc);
    }
}

static void *log_thread(void *opaque)
{
    static Hitch hitches[MAX_HITCHES];
    int lines = 0;

    pthread_setname_np("xemu-hitch-log");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);

    pthread_mutex_lock(&state.lock);
    for (;;) {
        while (!state.print) {
            pthread_cond_wait(&state.cond, &state.lock);
        }
        int n = state.num_hitches, num_disks = state.num_disks;
        Disk disks[MAX_DISKS];
        memcpy(hitches, state.hitches, sizeof(hitches));
        memcpy(disks, state.disks, sizeof(disks));
        state.num_hitches = 0;
        state.print = false;
        pthread_mutex_unlock(&state.lock);
        for (int i = 0; i < n && lines < MAX_LINES; i++, lines++) {
            log_hitch(&hitches[i], disks, num_disks);
        }
        pthread_mutex_lock(&state.lock);
    }
    return NULL;
}

void xemu_ios_hitch_set_cpu(uintptr_t jit_lo, uintptr_t jit_hi,
                            bool (*guest_read)(void *opaque, uint64_t addr,
                                               void *buf, size_t len),
                            bool (*block_at)(uintptr_t host_pc,
                                             XemuIosProfileBlock *block),
                            void *opaque)
{
    pthread_t thread;

    pthread_mutex_lock(&state.lock);
    bool first = !state.cpu;
    state.jit_lo = jit_lo;
    state.jit_hi = jit_hi;
    state.guest_read = guest_read;
    state.block_at = block_at;
    state.cpu = opaque;
    pthread_mutex_unlock(&state.lock);
    if (first && pthread_create(&thread, NULL, log_thread, NULL) == 0) {
        pthread_detach(thread);
    }
}

void xemu_ios_hitch_log(void)
{
    g_autoptr(GString) line = g_string_new(NULL);
    int64_t now = now_ns();

    pthread_mutex_lock(&state.lock);
    for (int i = 0; i < state.num_disks; i++) {
        Disk *d = &state.disks[i];
        count_busy(d, now);
        if (d->window.busy_ns) {
            append_disk(line, &d->window, d->is_dvd);
        }
        d->window = (DiskUse){ 0 };
    }
    if (state.num_hitches) {
        state.print = true;
        pthread_cond_signal(&state.cond);
    }
    pthread_mutex_unlock(&state.lock);
    if (line->len) {
        fprintf(stderr, "xemu_ios: disks:%s\n", line->str + 2);
    }
}
