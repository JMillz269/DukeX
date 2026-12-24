/*
 * HRTF Filter
 *
 * Copyright (c) 2025 Matt Borgerson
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

#ifndef HW_XBOX_MCPX_HRTF_H
#define HW_XBOX_MCPX_HRTF_H

#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <math.h>

#include "hw/xbox/mcpx/apu/apu_regs.h"

#define HRTF_SAMPLES_PER_FRAME  NUM_SAMPLES_PER_FRAME
#define HRTF_NUM_TAPS           31
#define HRTF_MAX_DELAY_SAMPLES  42
#define HRTF_BUFLEN             (HRTF_NUM_TAPS + HRTF_MAX_DELAY_SAMPLES)
#define HRTF_PARAM_SMOOTH_ALPHA 0.01f

/* The taps rounded up to whole vectors; the coefficient of the last one is 0 */
#define HRTF_PADDED_TAPS 32

typedef float HrtfVec __attribute__((vector_size(16)));

typedef struct {
    /*
     * The newest sample is at buf_pos, older ones follow it. Each is stored a
     * second time HRTF_BUFLEN further on, so that they never wrap around.
     */
    int buf_pos;
    struct {
        float buf[2 * HRTF_BUFLEN + 4];
        float hrir_coeff_cur[HRTF_PADDED_TAPS];
        float hrir_coeff_tar[HRTF_PADDED_TAPS];
    } ch[2];
    float itd_cur;
    float itd_tar;
    /* The current parameters no longer move towards the target */
    bool settled;
} HrtfFilter;

static inline void hrtf_filter_init(HrtfFilter *f)
{
    memset(f, 0, sizeof(*f));
}

static inline void hrtf_filter_clear_history(HrtfFilter *f)
{
    f->buf_pos = 0;
    memset(f->ch[0].buf, 0, sizeof(f->ch[0].buf));
    memset(f->ch[1].buf, 0, sizeof(f->ch[1].buf));
}

static inline void
hrtf_filter_set_target_params(HrtfFilter *f, float hrir_coeff[2][HRTF_NUM_TAPS],
                              float itd)
{
    f->settled = false;
    f->itd_tar =
        fmaxf(-HRTF_MAX_DELAY_SAMPLES, fminf(itd, HRTF_MAX_DELAY_SAMPLES));

    for (int ch = 0; ch < 2; ch++) {
        float *coeff = f->ch[ch].hrir_coeff_tar;
        memcpy(coeff, hrir_coeff[ch], HRTF_NUM_TAPS * sizeof(coeff[0]));

        // Normalize coefficients for unity filter gain
        float s = 0.0f;
        for (int k = 0; k < HRTF_NUM_TAPS; k++) {
            s += fabsf(coeff[k]);
        }
        if (s == 0.0f || s == 1.0f) {
            break;
        }
        for (int k = 0; k < HRTF_NUM_TAPS; k++) {
            coeff[k] /= s;
        }
    }
}

static inline float hrtf_filter_smooth_param(float cur, float tar)
{
    // FIXME: Match hardware parameter transition
    return cur + HRTF_PARAM_SMOOTH_ALPHA * (tar - cur);
}

static inline HrtfVec hrtf_load(const float *p)
{
    HrtfVec v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void hrtf_filter_step_parameters(HrtfFilter *f)
{
    const float a = HRTF_PARAM_SMOOTH_ALPHA;
    const HrtfVec alpha = { a, a, a, a };

    for (int ch = 0; ch < 2; ch++) {
        float *coeff_cur = f->ch[ch].hrir_coeff_cur;
        float *coeff_tar = f->ch[ch].hrir_coeff_tar;
        for (int k = 0; k < HRTF_PADDED_TAPS; k += 4) {
            HrtfVec cur = hrtf_load(&coeff_cur[k]);
            cur += alpha * (hrtf_load(&coeff_tar[k]) - cur);
            memcpy(&coeff_cur[k], &cur, sizeof(cur));
        }
    }
    f->itd_cur = hrtf_filter_smooth_param(f->itd_cur, f->itd_tar);
}

/* Steps the parameters, and notes when that no longer changes them */
static inline void hrtf_filter_check_settled(HrtfFilter *f)
{
    float cur[2][HRTF_PADDED_TAPS];
    float itd = f->itd_cur;

    for (int ch = 0; ch < 2; ch++) {
        memcpy(cur[ch], f->ch[ch].hrir_coeff_cur, sizeof(cur[ch]));
    }
    hrtf_filter_step_parameters(f);
    f->settled = !memcmp(&itd, &f->itd_cur, sizeof(itd)) &&
                 !memcmp(cur[0], f->ch[0].hrir_coeff_cur, sizeof(cur[0])) &&
                 !memcmp(cur[1], f->ch[1].hrir_coeff_cur, sizeof(cur[1]));
}

/* HRIR convolution, with linear interpolation for a delay between samples */
static inline float hrtf_filter_convolve(const float *coeff, const float *s,
                                         float dfrac)
{
    const HrtfVec frac = { dfrac, dfrac, dfrac, dfrac };
    HrtfVec acc[2] = { { 0 }, { 0 } };

    for (int k = 0; k < HRTF_PADDED_TAPS; k += 8) {
        for (int i = 0; i < 2; i++) {
            HrtfVec s1 = hrtf_load(&s[k + 4 * i]);
            HrtfVec s2 = hrtf_load(&s[k + 4 * i + 1]);
            acc[i] += hrtf_load(&coeff[k + 4 * i]) * (s1 + frac * (s2 - s1));
        }
    }
    acc[0] += acc[1];
    return (acc[0][0] + acc[0][1]) + (acc[0][2] + acc[0][3]);
}

static inline void hrtf_filter_process(HrtfFilter *f,
                                       float in[HRTF_SAMPLES_PER_FRAME][2],
                                       float out[HRTF_SAMPLES_PER_FRAME][2])
{
    for (int n = 0; n < HRTF_SAMPLES_PER_FRAME; n++) {
        if (!f->settled) {
            if (n == 0) {
                hrtf_filter_check_settled(f);
            } else {
                hrtf_filter_step_parameters(f);
            }
        }

        f->buf_pos = f->buf_pos ? f->buf_pos - 1 : HRTF_BUFLEN - 1;

        for (int ch = 0; ch < 2; ch++) {
            float *buf = &f->ch[ch].buf[f->buf_pos];

            // Push new sample
            buf[0] = buf[HRTF_BUFLEN] = in[n][ch];

            // Interaural time difference (channel delay)
            float d = f->itd_cur * (ch == 0 ? +1.0f : -1.0f);
            if (d < 0.0f) {
                d = 0.0f;
            }
            int di = d;

            out[n][ch] = hrtf_filter_convolve(f->ch[ch].hrir_coeff_cur,
                                              &buf[di], d - di);
        }
    }
}

#endif
