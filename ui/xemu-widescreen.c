/*
 * xemu wide screen handler
 *
 * Copyright (c) 2023 Matt Borgerson
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "xemu-widescreen.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static bool g_widescreen = false;

void xemu_set_widescreen(bool widescreen)
{
    g_widescreen = widescreen;
}

bool xemu_get_widescreen(void)
{
    return g_widescreen;
}

/* -1 until first read from the environment */
static int g_display_aspect = -1;
static int g_display_fit = -1;

void xemu_ios_set_display_aspect(int mode)
{
    if (mode >= XEMU_IOS_ASPECT_AUTO && mode <= XEMU_IOS_ASPECT_NATIVE) {
        __atomic_store_n(&g_display_aspect, mode, __ATOMIC_RELAXED);
    }
}

void xemu_ios_set_display_fit(int mode)
{
    if (mode == XEMU_IOS_FIT_SCALE || mode == XEMU_IOS_FIT_STRETCH) {
        __atomic_store_n(&g_display_fit, mode, __ATOMIC_RELAXED);
    }
}

static int env_aspect(void)
{
    const char *env = getenv("XEMU_IOS_PRESENTER_ASPECT");

    if (env) {
        if (!strcmp(env, "4:3") || !strcmp(env, "4x3")) {
            return XEMU_IOS_ASPECT_4X3;
        }
        if (!strcmp(env, "16:9") || !strcmp(env, "16x9")) {
            return XEMU_IOS_ASPECT_16X9;
        }
        if (!strcmp(env, "native")) {
            return XEMU_IOS_ASPECT_NATIVE;
        }
    }
    return XEMU_IOS_ASPECT_AUTO;
}

static int env_fit(void)
{
    const char *env = getenv("XEMU_IOS_PRESENTER_FIT");

    return env && !strcmp(env, "stretch") ? XEMU_IOS_FIT_STRETCH :
                                            XEMU_IOS_FIT_SCALE;
}

float xemu_ios_display_aspect(unsigned int width, unsigned int height)
{
    int aspect = __atomic_load_n(&g_display_aspect, __ATOMIC_RELAXED);
    int fit = __atomic_load_n(&g_display_fit, __ATOMIC_RELAXED);

    if (aspect < 0) {
        aspect = env_aspect();
        /* A setter that ran meanwhile wins */
        int unset = -1;
        __atomic_compare_exchange_n(&g_display_aspect, &unset, aspect, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        aspect = __atomic_load_n(&g_display_aspect, __ATOMIC_RELAXED);
    }
    if (fit < 0) {
        fit = env_fit();
        int unset = -1;
        __atomic_compare_exchange_n(&g_display_fit, &unset, fit, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        fit = __atomic_load_n(&g_display_fit, __ATOMIC_RELAXED);
    }

    if (fit == XEMU_IOS_FIT_STRETCH) {
        return 0.0f;
    }
    switch (aspect) {
    case XEMU_IOS_ASPECT_4X3:
        return 4.0f / 3.0f;
    case XEMU_IOS_ASPECT_16X9:
        return 16.0f / 9.0f;
    case XEMU_IOS_ASPECT_NATIVE:
        if (width && height) {
            return width / (float)height;
        }
        break;
    default:
        break;
    }
    return xemu_get_widescreen() ? 16.0f / 9.0f : 4.0f / 3.0f;
}

/*
 * Game region within the drawable, in units of 1/65536 of its size. Position
 * and size are separate atomics; a reader may pair an old position with a
 * new size for one frame, which only shows for that frame.
 */
static uint64_t g_region_pos; /* x << 32 | y */
static uint64_t g_region_size; /* w << 32 | h, 0 = the whole drawable */

static uint32_t region_unit(float v)
{
    if (!(v > 0.0f)) {
        return 0;
    }
    return v >= 1.0f ? 65536u : (uint32_t)(v * 65536.0f + 0.5f);
}

void xemu_ios_set_display_region(float x, float y, float width, float height)
{
    if (!(width > 0.0f) || !(height > 0.0f)) {
        __atomic_store_n(&g_region_size, 0, __ATOMIC_RELAXED);
        return;
    }
    uint64_t pos = (uint64_t)region_unit(x) << 32 | region_unit(y);
    uint64_t size = (uint64_t)region_unit(width) << 32 | region_unit(height);
    __atomic_store_n(&g_region_pos, pos, __ATOMIC_RELAXED);
    __atomic_store_n(&g_region_size, size, __ATOMIC_RELAXED);
}

bool xemu_ios_display_region(double target_width, double target_height,
                             double *x, double *y, double *width,
                             double *height)
{
    uint64_t size = __atomic_load_n(&g_region_size, __ATOMIC_RELAXED);
    uint64_t pos = __atomic_load_n(&g_region_pos, __ATOMIC_RELAXED);
    double w = (double)(uint32_t)(size >> 32) / 65536.0;
    double h = (double)(uint32_t)size / 65536.0;
    double px = (double)(uint32_t)(pos >> 32) / 65536.0;
    double py = (double)(uint32_t)pos / 65536.0;

    if (!size || w <= 0.0 || h <= 0.0) {
        return false;
    }
    /* Keep it inside the drawable */
    w = w > 1.0 ? 1.0 : w;
    h = h > 1.0 ? 1.0 : h;
    px = px + w > 1.0 ? 1.0 - w : px;
    py = py + h > 1.0 ? 1.0 - h : py;

    *x = px * target_width;
    *y = py * target_height;
    *width = w * target_width;
    *height = h * target_height;
    return true;
}

/*
 * The app's 60 Hz display link reports each tick (CACurrentMediaTime base):
 * when it fired and when its frame is due on screen. Doubles stored as bits.
 */
static uint64_t g_tick_target_bits;
static uint64_t g_tick_period_bits;

static uint64_t double_bits(double v)
{
    uint64_t b;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static double bits_double(uint64_t b)
{
    double v;
    memcpy(&v, &b, sizeof(v));
    return v;
}

void xemu_ios_set_display_tick(double timestamp, double target_timestamp)
{
    double period = target_timestamp - timestamp;
    if (!(period > 0.001) || period > 0.1) {
        return;
    }
    __atomic_store_n(&g_tick_period_bits, double_bits(period), __ATOMIC_RELAXED);
    __atomic_store_n(&g_tick_target_bits, double_bits(target_timestamp),
                     __ATOMIC_RELAXED);
}

bool xemu_ios_next_display_tick(double now, double min_ahead, double *tick)
{
    double target = bits_double(
        __atomic_load_n(&g_tick_target_bits, __ATOMIC_RELAXED));
    double period = bits_double(
        __atomic_load_n(&g_tick_period_bits, __ATOMIC_RELAXED));

    if (!(period > 0.0) || !(target > 0.0) || now - target > 0.5 ||
        target - now > 0.5) {
        return false; /* No display link running, or stale */
    }
    double want = now + min_ahead;
    double k = ceil((want - target) / period);
    *tick = target + k * period;
    return true;
}
