/*
 * QEMU MCPX Audio Processing Unit implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_int.h"
#ifdef CONFIG_IOS
#include "ui/xemu-ios-qos.h"
#include "ui/xemu-ios-tcg-profile.h"
#endif

MCPXAPUState *g_state; // Used via debug handlers

static void update_irq(MCPXAPUState *d)
{
    if (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    }
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) &
         d->regs[NV_PAPU_IEN])) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        // fprintf(stderr, "mcpx irq raise ien=%08x ists=%08x\n",
        //         d->regs[NV_PAPU_IEN], d->regs[NV_PAPU_ISTS]);
        pci_irq_assert(PCI_DEVICE(d));
    } else {
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        // fprintf(stderr, "mcpx irq lower ien=%08x ists=%08x\n",
        //         d->regs[NV_PAPU_IEN], d->regs[NV_PAPU_ISTS]);
        pci_irq_deassert(PCI_DEVICE(d));
    }
}

static bool apu_sample_clock(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("XEMU_IOS_APU_SAMPLE_CLOCK");
        on = !(v && v[0] == '0');
    }
    return on;
}

static uint64_t mcpx_apu_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;

    uint64_t r = 0;
    switch (addr) {
    case NV_PAPU_XGSCNT:
        /*
         * Global sample counter: samples the APU has produced. DirectSound
         * times buffers with it. The old value (virtual ns / 100, ~208x too
         * fast) made it think one-shot sounds had finished after a few ms
         * and release them: Hunter's gunshots played 2-25%. Upstream xemu
         * bff2145fc. XEMU_IOS_APU_SAMPLE_CLOCK=0 restores the old value.
         */
        if (apu_sample_clock()) {
            r = (uint64_t)qatomic_read(&d->ep_frame_div) * NUM_SAMPLES_PER_FRAME;
        } else {
            r = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 100;
        }
        break;
    case NV_PAPU_FEDECMETH:
    case NV_PAPU_FEDECPARAM:
        /*
         * The Xbox holds back the methods that come after a trap. They are
         * done at once here, and must not change what the game reads about it.
         */
        r = qatomic_read(&d->regs[addr]);
        if ((qatomic_read(&d->regs[NV_PAPU_FECTL]) &
             NV_PAPU_FECTL_FEMETHMODE) == NV_PAPU_FECTL_FEMETHMODE_TRAPPED &&
            d->vp.trap_method) {
            smp_rmb();
            r = addr == NV_PAPU_FEDECMETH ? d->vp.trap_method :
                                            d->vp.trap_argument;
        }
        break;
    default:
        if (addr < 0x20000) {
            r = qatomic_read(&d->regs[addr]);
        }
        break;
    }

    trace_mcpx_apu_reg_read(addr, size, r);
    return r;
}

static void mcpx_apu_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned int size)
{
    MCPXAPUState *d = opaque;

    trace_mcpx_apu_reg_write(addr, size, val);

    switch (addr) {
    case NV_PAPU_ISTS:
        /* the bits of the interrupts to clear are written */
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~val);
        update_irq(d);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FECTL:
    case NV_PAPU_SECTL:
        qatomic_set(&d->regs[addr], val);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FEMEMDATA:
        /* 'magic write'
         * This value is expected to be written to FEMEMADDR on completion of
         * something to do with notifies. Just do it now :/ */
        stl_le_phys(&address_space_memory, d->regs[NV_PAPU_FEMEMADDR], val);
        qatomic_set(&d->regs[addr], val);
        break;
    default:
        if (addr < 0x20000) {
            qatomic_set(&d->regs[addr], val);
        }
        break;
    }
}

static const MemoryRegionOps mcpx_apu_mmio_ops = {
    .read = mcpx_apu_read,
    .write = mcpx_apu_write,
};

static void throttle_update_debug(MCPXAPUState *d, int64_t now_us)
{
    if (d->throttle.deviation.last_us > 0) {
        int64_t dev = (now_us - d->throttle.deviation.last_us) - EP_FRAME_US;
        if (d->throttle.deviation.count == 0) {
            d->throttle.deviation.min_us = d->throttle.deviation.max_us = dev;
        } else {
            d->throttle.deviation.min_us = MIN(dev, d->throttle.deviation.min_us);
            d->throttle.deviation.max_us = MAX(dev, d->throttle.deviation.max_us);
        }
        d->throttle.deviation.sum_us += dev;
        d->throttle.deviation.count++;
    }
    d->throttle.deviation.last_us = now_us;
}

static void throttle_publish_debug(MCPXAPUState *d)
{
    int pacing_sum = d->throttle.pacing.backoff + d->throttle.pacing.ok +
                     d->throttle.pacing.speedup;
    if (d->throttle.deviation.count == 0 || pacing_sum == 0) {
        return;
    }
    g_dbg.throttle.pacing.backoff = (float)d->throttle.pacing.backoff / pacing_sum;
    g_dbg.throttle.pacing.ok = (float)d->throttle.pacing.ok / pacing_sum;
    g_dbg.throttle.pacing.speedup = (float)d->throttle.pacing.speedup / pacing_sum;
    g_dbg.throttle.deviation.min_us = d->throttle.deviation.min_us;
    g_dbg.throttle.deviation.avg_us = d->throttle.deviation.sum_us / d->throttle.deviation.count;
    g_dbg.throttle.deviation.max_us = d->throttle.deviation.max_us;
    if (d->throttle.queued_bytes_count > 0) {
        g_dbg.throttle.latency.min_ms = d->throttle.queued_bytes_min / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.avg_ms = d->throttle.queued_bytes_sum /
            (d->throttle.queued_bytes_count * (float)MONITOR_BYTES_PER_MS);
        g_dbg.throttle.latency.max_ms = d->throttle.queued_bytes_max / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.low_ms = d->monitor.queued_bytes_low / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.high_ms = d->monitor.queued_bytes_high / (float)MONITOR_BYTES_PER_MS;
    }
    d->throttle.pacing.backoff = d->throttle.pacing.ok = d->throttle.pacing.speedup = 0;
    d->throttle.deviation.min_us = d->throttle.deviation.max_us = d->throttle.deviation.sum_us = 0;
    d->throttle.deviation.count = 0;
    d->throttle.queued_bytes_min = d->throttle.queued_bytes_max = 0;
    d->throttle.queued_bytes_sum = 0;
    d->throttle.queued_bytes_count = 0;
}

static void throttle_record_queue(MCPXAPUState *d, int queued_bytes)
{
    if (d->throttle.queued_bytes_count == 0) {
        d->throttle.queued_bytes_min = d->throttle.queued_bytes_max = queued_bytes;
    } else {
        d->throttle.queued_bytes_min = MIN(queued_bytes, d->throttle.queued_bytes_min);
        d->throttle.queued_bytes_max = MAX(queued_bytes, d->throttle.queued_bytes_max);
    }
    d->throttle.queued_bytes_sum += queued_bytes;
    d->throttle.queued_bytes_count++;
    if (queued_bytes >= d->monitor.queued_bytes_high) {
        d->throttle.pacing.backoff++;
    } else if (queued_bytes <= d->monitor.queued_bytes_low) {
        d->throttle.pacing.speedup++;
    } else {
        d->throttle.pacing.ok++;
    }
}

#ifdef CONFIG_IOS
/*
 * "CPU: Efficiency Threads" = Audio: this thread runs at utility priority, so
 * that iOS can use the efficiency cores for it. If the emulated CPU waits for
 * d->lock, the kernel lends this thread its priority meanwhile.
 *
 * An EP frame, 8 frames of this thread, has to be done in 5.3 ms. Add up what
 * they take beyond APU_QOS_BUDGET_NS. A single late one does not matter, some
 * sound is queued. If it gets too much (new DSP code to translate, slow or busy
 * cores), go back to normal priority for a while.
 */
#define APU_QOS_BUDGET_NS (4 * SCALE_MS)
#define APU_QOS_LATE_MAX_NS (8 * SCALE_MS)
#define APU_QOS_NORMAL_EP_FRAMES 1875 /* 10 s */

static struct {
    int timer_kq; /* -1: leave the priority alone */
    bool low;
    int64_t work_ns; /* since the last EP frame, without waits */
    int64_t late_ns;
    int normal_ep_frames; /* left at normal priority */
    int low_ep_frames; /* for the log */
    int raised;
} apu_qos = { .timer_kq = -1 };

static void apu_qos_init(void)
{
    apu_qos.low = false;
    apu_qos.work_ns = 0;
    apu_qos.late_ns = 0;
    apu_qos.normal_ep_frames = APU_QOS_NORMAL_EP_FRAMES;
    apu_qos.timer_kq = xemu_ios_qos_wanted(XEMU_IOS_QOS_AUDIO) ? kqueue() : -1;
    fprintf(stderr, "xemu_ios: qos: mcpx.apu_thread %s\n",
            apu_qos.timer_kq >= 0 ? "uses utility priority when it can" :
                                    "keeps its normal priority");
}

static void apu_qos_finalize(void)
{
    if (apu_qos.timer_kq >= 0) {
        close(apu_qos.timer_kq);
        apu_qos.timer_kq = -1;
    }
}

/* Once per EP frame */
static void apu_qos_update(void)
{
    if (apu_qos.timer_kq < 0) {
        return;
    }

    apu_qos.late_ns += apu_qos.work_ns - APU_QOS_BUDGET_NS;
    apu_qos.late_ns = MAX(apu_qos.late_ns, 0);
    apu_qos.work_ns = 0;

    if (apu_qos.late_ns > APU_QOS_LATE_MAX_NS) {
        apu_qos.late_ns = 0;
        apu_qos.normal_ep_frames = APU_QOS_NORMAL_EP_FRAMES;
        if (apu_qos.low) {
            apu_qos.low = xemu_ios_set_low_priority(false) != 0;
            apu_qos.raised++;
        }
    } else if (!apu_qos.low && --apu_qos.normal_ep_frames <= 0) {
        apu_qos.low = xemu_ios_set_low_priority(true) == 0;
        apu_qos.normal_ep_frames = APU_QOS_NORMAL_EP_FRAMES;
    }
    apu_qos.low_ep_frames += apu_qos.low;
}
#endif

/* Waits @ms or less with d->lock released */
static void throttle_wait(MCPXAPUState *d, int ms)
{
    d->in_throttle = true;
#ifdef CONFIG_IOS
    if (apu_qos.timer_kq >= 0) {
        qemu_mutex_unlock(&d->lock);
        xemu_ios_sleep_on_time(apu_qos.timer_kq, ms * 1000);
        qemu_mutex_lock(&d->lock);
        d->in_throttle = false;
        return;
    }
#endif
    qemu_cond_timedwait(&d->cond, &d->lock, ms);
    d->in_throttle = false;
}

static void throttle(MCPXAPUState *d)
{
    if (d->ep_frame_div % 8) {
        return;
    }

#ifdef CONFIG_IOS
    apu_qos_update();
#endif

    int64_t start_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    throttle_update_debug(d, start_us);
    int queued_bytes = -1;

    if (d->monitor.stream) {
        queued_bytes = SDL_GetAudioStreamQueued(d->monitor.stream);
        if (queued_bytes >= 0) {
            throttle_record_queue(d, queued_bytes);
        }
        while (!d->pause_requested && queued_bytes >= d->monitor.queued_bytes_high) {
            throttle_wait(d, EP_FRAME_US / 1000);
            if (d->pause_requested) {
                break;
            }
            queued_bytes = SDL_GetAudioStreamQueued(d->monitor.stream);
        }
    }

    if (queued_bytes < 0 || queued_bytes > d->monitor.queued_bytes_low) {
        int64_t now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        if (d->next_frame_time_us == 0 ||
            now_us - d->next_frame_time_us > EP_FRAME_US) {
            d->next_frame_time_us = now_us;
        }
        while (!d->pause_requested) {
            now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
            int64_t remaining_ms = (d->next_frame_time_us - now_us) / 1000;
            if (remaining_ms > 0) {
                throttle_wait(d, remaining_ms);
            } else {
                break;
            }
        }
        d->next_frame_time_us += EP_FRAME_US;

        /* Avoid drift toward watermark */
        if (queued_bytes >= 0) {
            int mid = (d->monitor.queued_bytes_low +
                       d->monitor.queued_bytes_high) / 2;
            d->next_frame_time_us += (queued_bytes > mid) - (queued_bytes < mid);
        }
    }
}

#ifdef CONFIG_IOS
#define APU_SLOW_FRAME_NS (10 * SCALE_MS)

static struct {
    int64_t last_ns;
    int64_t part_ns[APU_PART__COUNT]; /* of this frame */
    int64_t total_ns[APU_PART__COUNT];
    int64_t frame_max_ns;
    int64_t window_start_ns;
    int frames;
} frame_time;

static int64_t lock_wait_ns, lock_wait_max_ns;
static int lock_waits;

void mcpx_apu_frame_part_done(APUFramePart part)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    frame_time.part_ns[part] += now - frame_time.last_ns;
    frame_time.last_ns = now;
}

void mcpx_apu_note_lock_wait(int64_t ns)
{
    /* Written with the BQL held, taken by the APU thread: may miss one */
    qatomic_set(&lock_wait_ns, qatomic_read(&lock_wait_ns) + ns);
    qatomic_set(&lock_wait_max_ns, MAX(qatomic_read(&lock_wait_max_ns), ns));
    qatomic_set(&lock_waits, qatomic_read(&lock_waits) + 1);
}

static void frame_time_print(const char *what, const int64_t *ns)
{
    fprintf(stderr,
            "xemu_ios: audio: %s: voice_list=%.1fms locked_voice=%.1fms "
            "voices=%.1fms mixbuf=%.1fms gp=%.1fms ep=%.1fms output=%.1fms",
            what, ns[APU_PART_VOICE_LIST] / 1e6,
            ns[APU_PART_LOCKED_VOICE] / 1e6, ns[APU_PART_VOICES] / 1e6,
            ns[APU_PART_MIXBUF] / 1e6, ns[APU_PART_GP] / 1e6,
            ns[APU_PART_EP] / 1e6, ns[APU_PART_OUTPUT] / 1e6);
}

static int64_t frame_time_begin(void)
{
    memset(frame_time.part_ns, 0, sizeof(frame_time.part_ns));
    frame_time.last_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    return frame_time.last_ns;
}

/*
 * The emulated CPU waits for this thread when it locks a voice, with the BQL
 * held: a frame that takes long freezes picture, sound and touch. Log what
 * such a frame did, and where the time goes over 5 s.
 */
static void frame_time_end(MCPXAPUState *d, int64_t start_ns)
{
    static int slow_lines;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    int64_t frame_ns = now - start_ns;

    for (int i = 0; i < APU_PART__COUNT; i++) {
        frame_time.total_ns[i] += frame_time.part_ns[i];
    }
    frame_time.frames++;
    frame_time.frame_max_ns = MAX(frame_time.frame_max_ns, frame_ns);
    apu_qos.work_ns += frame_ns - frame_time.part_ns[APU_PART_LOCKED_VOICE];

    if (frame_ns >= APU_SLOW_FRAME_NS && slow_lines < 200) {
        slow_lines++;
        frame_time_print("slow frame", frame_time.part_ns);
        fprintf(stderr, " total=%.1fms\n", frame_ns / 1e6);
    }

    if (!frame_time.window_start_ns) {
        frame_time.window_start_ns = start_ns;
    }
    if (now - frame_time.window_start_ns < 5 * NANOSECONDS_PER_SECOND) {
        return;
    }

    frame_time_print("thread", frame_time.total_ns);
    fprintf(stderr,
            " frames=%d frame_max=%.1fms | cpu waited for it: %d times %.1fms "
            "max=%.1fms | low_priority=%d%% raised=%d\n",
            frame_time.frames, frame_time.frame_max_ns / 1e6,
            qatomic_xchg(&lock_waits, 0), qatomic_xchg(&lock_wait_ns, 0) / 1e6,
            qatomic_xchg(&lock_wait_max_ns, 0) / 1e6,
            apu_qos.low_ep_frames * 8 * 100 / frame_time.frames,
            apu_qos.raised);
    apu_qos.low_ep_frames = 0;
    apu_qos.raised = 0;
    dsp_log_stats(d->gp.dsp);
    dsp_log_stats(d->ep.dsp);

    memset(frame_time.total_ns, 0, sizeof(frame_time.total_ns));
    frame_time.frame_max_ns = 0;
    frame_time.frames = 0;
    frame_time.window_start_ns = now;
}

/*
 * This thread computes up to 8 frames without waiting, so without releasing
 * d->lock. Releasing it for a moment is not enough, this thread would have it
 * back before the other one runs: wait until the emulated CPU had it. Its wait
 * is then one frame at most.
 */
static void offer_lock(MCPXAPUState *d)
{
    d->waits_for_cpu = true;
    while (qatomic_read(&d->lock_waiters)) {
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
    }
    d->waits_for_cpu = false;
}
#endif

static void se_frame(MCPXAPUState *d)
{
#ifdef CONFIG_IOS
    int64_t frame_start_ns = frame_time_begin();
#endif
    mcpx_apu_update_dsp_preference(d);
    mcpx_debug_begin_frame();
    g_dbg.gp_realtime = d->gp.realtime;
    g_dbg.ep_realtime = d->ep.realtime;

    int64_t start_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    int64_t elapsed_us = start_us - d->frame_count_time_us;
    if (elapsed_us >= 1000000) {
        /* A rudimentary calculation to determine approximately how taxed the APU
         * thread is, by measuring how much time we spend building frames.
         * =1: thread is not sleeping and likely falling behind realtime
         * <1: thread is able to complete work on time
         */
        g_dbg.utilization = (double)d->frame_work_acc_us / (double)elapsed_us;
        g_dbg.frames_processed = (int)(d->frame_count * 1000000.0 / elapsed_us + 0.5);
        throttle_publish_debug(d);

        d->frame_count_time_us = start_us;
        d->frame_count = 0;
        d->frame_work_acc_us = 0;
    }
    d->frame_count++;

    /* Buffer for all mixbins for this frame */
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME] = { 0 };

    mcpx_apu_vp_frame(d, mixbins);
    mcpx_apu_dsp_frame(d, mixbins);
    mcpx_apu_monitor_frame(d);
    mcpx_apu_frame_part_done(APU_PART_OUTPUT);

    d->ep_frame_div++;
    d->frame_work_acc_us += qemu_clock_get_us(QEMU_CLOCK_REALTIME) - start_us;

    mcpx_debug_end_frame();
#ifdef CONFIG_IOS
    frame_time_end(d, frame_start_ns);
#endif
}

/* No frames now: off, or the game has to deal with a trap first */
static bool fe_is_stopped(MCPXAPUState *d)
{
    int xcntmode =
        GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]), NV_PAPU_SECTL_XCNTMODE);
    uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);

    return xcntmode == NV_PAPU_SECTL_XCNTMODE_OFF ||
           (fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) ||
           (fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED);
}

#ifdef CONFIG_IOS
/* For target/i386/tcg/misc_helper.c */
void xemu_ios_report_stopped_voice(void);

/*
 * The emulated CPU sleeps in a waiting loop, and a voice has stopped since the
 * last time. From its thread, without the BQL.
 *
 * The next frame finds such a voice and traps, and the game takes it out of the
 * list. A game that stops a voice may wait for that. On the Xbox a frame comes
 * every 0.67 ms, but the APU thread computes eight at once and then waits for
 * up to 5.3 ms. Halo 2 stops many voices in a row when it loads the next part
 * of a level, and waited up to 74 ms for them (log 77ca3042). So tell it now,
 * unless the APU thread is computing frames and will do so itself.
 */
void xemu_ios_report_stopped_voice(void)
{
    MCPXAPUState *d = g_state;

    bql_lock();
    if (!qemu_mutex_trylock(&d->lock)) {
        if (d->in_throttle && !fe_is_stopped(d)) {
            mcpx_apu_vp_report_idle_voice(d);
            if (d->set_irq) {
                d->set_irq = false;
                update_irq(d);
            }
        }
        qemu_mutex_unlock(&d->lock);
    }
    bql_unlock();
}
#endif

static void *mcpx_apu_frame_thread(void *arg)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(arg);
    bool throttled = false;
#ifdef CONFIG_IOS
    xemu_ios_profile_register_thread("mcpx.apu_thread");
    apu_qos_init();
#endif
    qemu_mutex_lock(&d->lock);
    while (!qatomic_read(&d->exiting)) {
        if (d->pause_requested) {
            throttled = false;
            d->is_idle = true;
            qemu_cond_signal(&d->idle_cond);
            qemu_cond_wait(&d->cond, &d->lock);
            d->is_idle = false;
            continue;
        }

        if (fe_is_stopped(d)) {
            d->set_irq = true;
        }

        if (d->set_irq) {
            d->set_irq = false;
            qemu_mutex_unlock(&d->lock);
            bql_lock();
            update_irq(d);
            bql_unlock();
            qemu_mutex_lock(&d->lock);
        }

        if (fe_is_stopped(d)) {
            qemu_cond_timedwait(&d->cond, &d->lock, 5);
            continue;
        }

        if (!throttled) {
            throttle(d);
            throttled = true;
            /* It may have trapped meanwhile (xemu_ios_report_stopped_voice) */
            continue;
        }
        throttled = false;
        se_frame(d);
#ifdef CONFIG_IOS
        offer_lock(d);
#endif
    }
    qemu_mutex_unlock(&d->lock);
#ifdef CONFIG_IOS
    apu_qos_finalize();
#endif
    return NULL;
}

static void mcpx_apu_wait_for_idle(MCPXAPUState *d)
{
    d->pause_requested = true;
    qemu_cond_signal(&d->cond);
    while (!d->is_idle) {
        qemu_cond_wait(&d->idle_cond, &d->lock);
    }
}

static void mcpx_apu_resume(MCPXAPUState *d)
{
    d->pause_requested = false;
    qemu_cond_signal(&d->cond);
}

static void mcpx_apu_reset_locked(MCPXAPUState *d)
{
    memset(d->regs, 0, sizeof(d->regs));

    mcpx_apu_vp_reset(d);

    /*
     * The DSPs are held in reset (GPRST, EPRST) until the guest starts them.
     * Otherwise they would go on with the last program, whose page tables in
     * RAM they can no longer find.
     */
    memset(d->gp.regs, 0, sizeof(d->gp.regs));
    memset(d->ep.regs, 0, sizeof(d->ep.regs));
    dsp_power_on(d->gp.dsp);
    dsp_power_on(d->ep.dsp);
    d->ep_frame_div = 0;
    d->set_irq = false;
}

static void mcpx_apu_reset_hold(Object *obj, ResetType type)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(obj);

    bql_unlock();
    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    mcpx_apu_reset_locked(d);
    mcpx_apu_resume(d);
    qemu_mutex_unlock(&d->lock);
    bql_lock();
}

// Note: This is handled as a VM state change and not as a `pre_save` callback
// because we want to quiesce the APU before any VM state is saved/restored to
// avoid corruption.
static void mcpx_apu_vm_state_change(void *opaque, bool running, RunState state)
{
    MCPXAPUState *d = opaque;

    if (!running) {
        bql_unlock();
        qemu_mutex_lock(&d->lock);
        mcpx_apu_wait_for_idle(d);
        if (d->gp.dsp) {
            dsp_sync_to_vm(d->gp.dsp);
        }
        if (d->ep.dsp) {
            dsp_sync_to_vm(d->ep.dsp);
        }
        qemu_mutex_unlock(&d->lock);
        bql_lock();
    } else {
        qemu_mutex_lock(&d->lock);
        if (d->gp.dsp) {
            dsp_sync_from_vm(d->gp.dsp);
        }
        if (d->ep.dsp) {
            dsp_sync_from_vm(d->ep.dsp);
        }
        mcpx_apu_resume(d);
        qemu_mutex_unlock(&d->lock);
    }
}

static int mcpx_apu_pre_load(void *opaque)
{
    MCPXAPUState *d = opaque;
    qemu_mutex_lock(&d->lock);
    mcpx_apu_reset_locked(d);
    qemu_mutex_unlock(&d->lock);
    return 0;
}

static void mcpx_apu_realize(PCIDevice *dev, Error **errp)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    dev->config[PCI_INTERRUPT_PIN] = 0x01;

    memory_region_init_io(&d->mmio, OBJECT(dev), &mcpx_apu_mmio_ops, d,
                          "mcpx-apu-mmio", 0x80000);

    memory_region_init_io(&d->vp.mmio, OBJECT(dev), &vp_ops, d,
                          "mcpx-apu-vp", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x20000, &d->vp.mmio);

    memory_region_init_io(&d->gp.mmio, OBJECT(dev), &gp_ops, d,
                          "mcpx-apu-gp", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x30000, &d->gp.mmio);

    memory_region_init_io(&d->ep.mmio, OBJECT(dev), &ep_ops, d,
                          "mcpx-apu-ep", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x50000, &d->ep.mmio);

    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &d->mmio);

    d->set_irq = false;
    d->exiting = false;
    d->is_idle = false;
    d->pause_requested = true;
    qemu_mutex_init(&d->lock);
    qemu_mutex_lock(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);

    mcpx_apu_vp_init(d);
    mcpx_apu_dsp_init(d);

    Error *local_err = NULL;
    mcpx_apu_monitor_init(d, &local_err);
    if (local_err) {
        warn_reportf_err(local_err, "mcpx_apu_monitor_init failed: ");
    }

    qemu_add_vm_change_state_handler(mcpx_apu_vm_state_change, d);
    qemu_thread_create(&d->apu_thread, "mcpx.apu_thread", mcpx_apu_frame_thread,
                       d, QEMU_THREAD_JOINABLE);
    mcpx_apu_wait_for_idle(d);
    qemu_mutex_unlock(&d->lock);
}

static void mcpx_apu_exitfn(PCIDevice *dev)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    bql_unlock();
    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    qatomic_set(&d->exiting, true);
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
    bql_lock();

    qemu_thread_join(&d->apu_thread);
    mcpx_apu_vp_finalize(d);
    mcpx_apu_monitor_finalize(d);
}

static bool vp_dsp_dma_read_count_needed(void *opaque)
{
    DSPDMAState *s = opaque;
    return s->dma_read_count != 0;
}

static const VMStateDescription vmstate_vp_dsp_dma_read_count = {
    .name = "mcpx-apu/dsp-state/dma/dma_read_count",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vp_dsp_dma_read_count_needed,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32(dma_read_count, DSPDMAState),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_vp_dsp_dma_state = {
    .name = "mcpx-apu/dsp-state/dma",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields      = (VMStateField[]) {
        VMSTATE_UINT32(configuration, DSPDMAState),
        VMSTATE_UINT32(control, DSPDMAState),
        VMSTATE_UINT32(start_block, DSPDMAState),
        VMSTATE_UINT32(next_block, DSPDMAState),
        VMSTATE_BOOL(error, DSPDMAState),
        VMSTATE_BOOL(eol, DSPDMAState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_vp_dsp_dma_read_count,
        NULL
    }
};

const VMStateDescription vmstate_vp_dsp_core_state = {
    .name = "mcpx-apu/dsp-state/core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields      = (VMStateField[]) {
        VMSTATE_UINT16(instr_cycle, DspCoreState),
        VMSTATE_UINT32(pc, DspCoreState),
        VMSTATE_UINT32_ARRAY(registers, DspCoreState, DSP_REG_MAX),
        VMSTATE_UINT32_2DARRAY(stack, DspCoreState, 2, 16),
        VMSTATE_UINT32_ARRAY(xram, DspCoreState, DSP_XRAM_SIZE),
        VMSTATE_UINT32_ARRAY(yram, DspCoreState, DSP_YRAM_SIZE),
        VMSTATE_UINT32_ARRAY(pram, DspCoreState, DSP_PRAM_SIZE),
        VMSTATE_UINT32_ARRAY(mixbuffer, DspCoreState, DSP_MIXBUFFER_SIZE),
        VMSTATE_UINT32_ARRAY(periph, DspCoreState, DSP_PERIPH_SIZE),
        VMSTATE_UINT32(loop_rep, DspCoreState),
        VMSTATE_UINT32(pc_on_rep, DspCoreState),
        VMSTATE_UINT16(interrupt_state, DspCoreState),
        VMSTATE_UINT16(interrupt_instr_fetch, DspCoreState),
        VMSTATE_UINT16(interrupt_save_pc, DspCoreState),
        VMSTATE_UINT16(interrupt_counter, DspCoreState),
        VMSTATE_UINT16(interrupt_ipl_to_raise, DspCoreState),
        VMSTATE_UINT16(interrupt_pipeline_count, DspCoreState),
        VMSTATE_INT16_ARRAY(interrupt_ipl, DspCoreState, 12),
        VMSTATE_UINT16_ARRAY(interrupt_is_pending, DspCoreState, 12),
        VMSTATE_UNUSED(4),   /* was num_inst */
        VMSTATE_UINT32(cur_inst_len, DspCoreState),
        VMSTATE_UINT32(cur_inst, DspCoreState),
        VMSTATE_UNUSED(273), /* was: unused(1) + disasm_memory_ptr(4) +
                              * exception_debugging(1) + disasm_prev_inst_pc(4) +
                              * disasm_is_looping(1) + disasm_cur_inst(4) +
                              * disasm_cur_inst_len(2) +
                              * disasm_registers_save(256) */
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_vp_dsp_state = {
    .name = "mcpx-apu/dsp-state",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_STRUCT(core, DSPState, 1, vmstate_vp_dsp_core_state, DspCoreState),
        VMSTATE_STRUCT(dma, DSPState, 1, vmstate_vp_dsp_dma_state, DSPDMAState),
        VMSTATE_INT32(save_cycles, DSPState),
        VMSTATE_UINT32(interrupts, DSPState),
        VMSTATE_END_OF_LIST()
    }
};


const VMStateDescription vmstate_vp_ssl_data = {
    .name = "mcpx_apu_voice_data",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(base, MCPXAPUVPSSLData, MCPX_HW_SSLS_PER_VOICE),
        VMSTATE_UINT8_ARRAY(count, MCPXAPUVPSSLData, MCPX_HW_SSLS_PER_VOICE),
        VMSTATE_INT32(ssl_index, MCPXAPUVPSSLData),
        VMSTATE_INT32(ssl_seg, MCPXAPUVPSSLData),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_mcpx_apu = {
    .name = "mcpx-apu",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = mcpx_apu_pre_load,
    .fields = (VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, MCPXAPUState),
        VMSTATE_STRUCT_POINTER(gp.dsp, MCPXAPUState, vmstate_vp_dsp_state,
                               DSPState),
        VMSTATE_UINT32_ARRAY(gp.regs, MCPXAPUState, 0x10000),
        VMSTATE_STRUCT_POINTER(ep.dsp, MCPXAPUState, vmstate_vp_dsp_state,
                               DSPState),
        VMSTATE_UINT32_ARRAY(ep.regs, MCPXAPUState, 0x10000),
        VMSTATE_UINT32_ARRAY(regs, MCPXAPUState, 0x20000),
        VMSTATE_UINT32(vp.inbuf_sge_handle, MCPXAPUState),
        VMSTATE_UINT32(vp.outbuf_sge_handle, MCPXAPUState),
        VMSTATE_STRUCT_ARRAY(vp.ssl, MCPXAPUState, MCPX_HW_MAX_VOICES, 1,
                             vmstate_vp_ssl_data, MCPXAPUVPSSLData),
        VMSTATE_INT32(vp.ssl_base_page, MCPXAPUState),
        VMSTATE_UINT8_ARRAY(vp.hrtf_submix, MCPXAPUState, 4),
        VMSTATE_UINT8(vp.hrtf_headroom, MCPXAPUState),
        VMSTATE_UINT8_ARRAY(vp.submix_headroom, MCPXAPUState, NUM_MIXBINS),
        VMSTATE_UINT64_ARRAY(vp.voice_locked, MCPXAPUState, 4),
        VMSTATE_END_OF_LIST()
    },
};

static void mcpx_apu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = PCI_DEVICE_ID_NVIDIA_MCPX_APU;
    k->revision = 177;
    k->class_id = PCI_CLASS_MULTIMEDIA_AUDIO;
    k->realize = mcpx_apu_realize;
    k->exit = mcpx_apu_exitfn;

    rc->phases.hold = mcpx_apu_reset_hold;

    dc->desc = "MCPX Audio Processing Unit";
    dc->vmsd = &vmstate_mcpx_apu;
}

static const TypeInfo mcpx_apu_info = {
    .name = "mcpx-apu",
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(MCPXAPUState),
    .class_init = mcpx_apu_class_init,
    .interfaces =
        (InterfaceInfo[]){
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            {},
        },
};

static void mcpx_apu_register(void)
{
    type_register_static(&mcpx_apu_info);
}
type_init(mcpx_apu_register);

void mcpx_apu_init(PCIBus *bus, int devfn, MemoryRegion *ram)
{
    PCIDevice *dev = pci_create_simple(bus, devfn, "mcpx-apu");
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    g_state = d;

    d->ram = ram;
    d->ram_ptr = memory_region_get_ram_ptr(d->ram);
    d->ram_size = memory_region_size(d->ram);
}
