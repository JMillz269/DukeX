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
