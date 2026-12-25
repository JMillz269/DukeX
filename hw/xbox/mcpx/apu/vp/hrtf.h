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
#define HRTF_PARAM_SMOOTH_ALPHA 0.01f

/* The taps rounded up to whole vectors; the coefficient of the last one is 0 */
#define HRTF_PADDED_TAPS 32

/*
 * Input kept from earlier frames: a sample is reached by the longest delay, one
 * more to interpolate, and the taps. Rounded up to whole vectors.
 */
#define HRTF_HISTORY 76

/* Differences to the target that are not worth following any further */
#define HRTF_COEFF_EPSILON 2.5e-7f
#define HRTF_ITD_EPSILON   1e-5f

typedef float HrtfVec __attribute__((vector_size(16)));

typedef struct {
    struct {
        float history[HRTF_HISTORY]; /* Oldest first */
        float hrir_coeff_cur[HRTF_PADDED_TAPS];
        float hrir_coeff_tar[HRTF_PADDED_TAPS];
    } ch[2];
    float itd_cur;
    float itd_tar;
    /* The current parameters have reached the target */
    bool settled;
} HrtfFilter;

static inline void hrtf_filter_init(HrtfFilter *f)
{
    memset(f, 0, sizeof(*f));
}

static inline void hrtf_filter_clear_history(HrtfFilter *f)
{
    memset(f->ch[0].history, 0, sizeof(f->ch[0].history));
    memset(f->ch[1].history, 0, sizeof(f->ch[1].history));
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

static inline HrtfVec hrtf_load(const float *p)
{
    HrtfVec v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void hrtf_store(float *p, HrtfVec v)
{
    memcpy(p, &v, sizeof(v));
}

/* (1 - HRTF_PARAM_SMOOTH_ALPHA) to the power of 1 to HRTF_SAMPLES_PER_FRAME */
static const float hrtf_decay[HRTF_SAMPLES_PER_FRAME] = {
    0.99000001f, 0.980099976f, 0.970299006f, 0.960596025f,
    0.950990021f, 0.94148016f, 0.932065368f, 0.922744691f,
    0.913517237f, 0.90438205f, 0.895338237f, 0.886384845f,
    0.877521038f, 0.868745804f, 0.860058367f, 0.851457775f,
    0.842943192f, 0.834513783f, 0.826168597f, 0.817906916f,
    0.809727848f, 0.801630616f, 0.793614268f, 0.785678148f,
    0.777821362f, 0.770043135f, 0.762342691f, 0.754719317f,
    0.747172117f, 0.739700377f, 0.732303381f, 0.724980354f,
};

/*
 * Convolve with one set of coefficients, or with two at once if @diff is not
 * NULL. Output i has the newest input at in[i]. Writes whole pairs of vectors,
 * so up to 7 more than @count.
 */
static inline void hrtf_convolve(const float *in, int count, const float *tar,
                                 const float *diff, float *out, float *diff_out)
{
    for (int i = 0; i < count; i += 8) {
        HrtfVec sum[2] = { { 0 }, { 0 } }, diff_sum[2] = { { 0 }, { 0 } };

        for (int k = 0; k < HRTF_NUM_TAPS; k++) {
            HrtfVec x0 = hrtf_load(&in[i - k]), x1 = hrtf_load(&in[i - k + 4]);

            sum[0] += x0 * tar[k];
            sum[1] += x1 * tar[k];
            if (diff) {
                diff_sum[0] += x0 * diff[k];
                diff_sum[1] += x1 * diff[k];
            }
        }
        hrtf_store(&out[i], sum[0]);
        hrtf_store(&out[i + 4], sum[1]);
        if (diff) {
            hrtf_store(&diff_out[i], diff_sum[0]);
            hrtf_store(&diff_out[i + 4], diff_sum[1]);
        }
    }
}

/*
 * The parameters move towards the target by HRTF_PARAM_SMOOTH_ALPHA of the
 * difference before each sample, so before sample n they are
 *   target + decay[n] * (current - target).
 * The filter is linear in its coefficients: instead of stepping them, convolve
 * the frame with the target and with the difference, and add the second times
 * decay[n]. A delay between samples interpolates between two outputs.
 *
 * Filters the first @channels channels in place. FIXME: Match hardware
 * parameter transition
 */
static inline void
hrtf_filter_process(HrtfFilter *f, float samples[2][HRTF_SAMPLES_PER_FRAME],
                    int channels)
{
    enum { N = HRTF_SAMPLES_PER_FRAME };
    const float *decay = hrtf_decay;
    float diff[2][HRTF_PADDED_TAPS];
    float itd_diff = f->itd_cur - f->itd_tar;

    if (!f->settled) {
        float largest = 0.0f;

        for (int ch = 0; ch < 2; ch++) {
            float *cur = f->ch[ch].hrir_coeff_cur;
            const float *tar = f->ch[ch].hrir_coeff_tar;

            for (int k = 0; k < HRTF_PADDED_TAPS; k++) {
                diff[ch][k] = cur[k] - tar[k];
                largest = fmaxf(largest, fabsf(diff[ch][k]));
                cur[k] = tar[k] + decay[N - 1] * diff[ch][k];
            }
        }
        f->itd_cur = f->itd_tar + decay[N - 1] * itd_diff;
        if (largest <= HRTF_COEFF_EPSILON &&
            fabsf(itd_diff) <= HRTF_ITD_EPSILON) {
            for (int ch = 0; ch < 2; ch++) {
                memcpy(f->ch[ch].hrir_coeff_cur, f->ch[ch].hrir_coeff_tar,
                       sizeof(f->ch[ch].hrir_coeff_cur));
            }
            f->itd_cur = f->itd_tar;
            f->settled = true;
        }
    }

    for (int ch = 0; ch < channels; ch++) {
        /* Interaural time difference (channel delay) */
        const float sign = ch == 0 ? 1.0f : -1.0f;
        float in[HRTF_HISTORY + N + 8];
        float out[2 * N + 8], diff_out[2 * N + 8];
        int whole[N];
        float frac[N];

        memcpy(in, f->ch[ch].history, sizeof(f->ch[ch].history));
        memcpy(&in[HRTF_HISTORY], samples[ch], N * sizeof(float));
        memset(&in[HRTF_HISTORY + N], 0, 8 * sizeof(float));
        memcpy(f->ch[ch].history, &in[N], sizeof(f->ch[ch].history));

        for (int n = 0; n < N; n++) {
            float itd = f->itd_tar + (f->settled ? 0.0f : decay[n] * itd_diff);
            float d = sign * itd;

            d = d > 0.0f ? d : 0.0f;
            whole[n] = d;
            frac[n] = d - whole[n];
        }

        /*
         * The delay changes by less than a sample from one to the next, so
         * the position in the input never goes back. One more before the first
         * for the interpolation.
         */
        int first = -whole[0] - 1;
        int count = N - 1 - whole[N - 1] - first + 1;
        const float *base = &in[HRTF_HISTORY + first];
        hrtf_convolve(base, count, f->ch[ch].hrir_coeff_tar,
                      f->settled ? NULL : diff[ch], out, diff_out);

        for (int n = 0; n < N; n += 4) {
            float a[4], b[4];
            int at = n - whole[n] - first;

            if (whole[n] == whole[n + 3]) {
                memcpy(a, &out[at], sizeof(a));
                memcpy(b, &out[at - 1], sizeof(b));
                if (!f->settled) {
                    for (int i = 0; i < 4; i++) {
                        a[i] += decay[n + i] * diff_out[at + i];
                        b[i] += decay[n + i] * diff_out[at + i - 1];
                    }
                }
            } else {
                for (int i = 0; i < 4; i++) {
                    at = n + i - whole[n + i] - first;
                    a[i] = out[at];
                    b[i] = out[at - 1];
                    if (!f->settled) {
                        a[i] += decay[n + i] * diff_out[at];
                        b[i] += decay[n + i] * diff_out[at - 1];
                    }
                }
            }
            for (int i = 0; i < 4; i++) {
                samples[ch][n + i] = a[i] + frac[n + i] * (b[i] - a[i]);
            }
        }
    }
}

#endif
