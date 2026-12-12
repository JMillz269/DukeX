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
#ifndef XEMU_WIDESCREEN
#define XEMU_WIDESCREEN

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void xemu_set_widescreen(bool widescreen);
bool xemu_get_widescreen(void);

/*
 * iOS presenter framing, as in xemu's Display settings. The app sets these at
 * launch (XEMU_IOS_PRESENTER_ASPECT / XEMU_IOS_PRESENTER_FIT) and may change
 * them while a game runs through the setters.
 */
enum {
    XEMU_IOS_ASPECT_AUTO,   /* 16:9 when the game asks for widescreen */
    XEMU_IOS_ASPECT_4X3,
    XEMU_IOS_ASPECT_16X9,
    XEMU_IOS_ASPECT_NATIVE, /* The framebuffer's own shape */
};
enum {
    XEMU_IOS_FIT_SCALE,   /* As large as fits, keeping the aspect ratio */
    XEMU_IOS_FIT_STRETCH, /* Fill the whole area */
};
void xemu_ios_set_display_aspect(int mode);
void xemu_ios_set_display_fit(int mode);
/*
 * The shape to show a width x height framebuffer at, or 0 to stretch it over
 * the whole area.
 */
float xemu_ios_display_aspect(unsigned int width, unsigned int height);

/*
 * Part of the drawable the game is shown in, as fractions of its size (from
 * the top left), for a game area smaller than the screen such as a touch
 * controller skin's screen. The layer stays full-screen so iOS can show it
 * without compositing it into a smaller view. A width or height of 0 means
 * the whole drawable. Called by the app at any time.
 */
void xemu_ios_set_display_region(float x, float y, float width, float height);
/*
 * Display timing from the app's display link (CACurrentMediaTime seconds):
 * the tick it fired at and when that frame is due on screen. The renderer
 * presents at the first tick at least min_ahead after now, so frames land
 * on an even 60 Hz grid even when iOS runs the panel at 120 Hz (touches).
 * Returns false without recent ticks.
 */
void xemu_ios_set_display_tick(double timestamp, double target_timestamp);
bool xemu_ios_next_display_tick(double now, double min_ahead, double *tick);

/*
 * On-screen controls artwork for the Metal renderer to draw into the frame,
 * so nothing is drawn over the game layer (iOS compositing the skin on top
 * cut frames reaching the screen to ~45/s; drawn by us, ~60: log 804fd43e).
 * Layers are drawn in id order (0 = background). Pixels are premultiplied
 * BGRA (copied). Positions are fractions of the screen from the top left;
 * state: alpha, scale about the layer's centre, then a translation (also
 * in fractions of the screen).
 */
#define XEMU_SKIN_MAX_LAYERS 64
typedef struct XemuSkinLayer {
    bool used;
    void *pixels;
    int width, height, stride;
    float x, y, w, h;
    float alpha, scale, tx, ty;
} XemuSkinLayer;
void xemu_ios_skin_set_enabled(int enabled);
void xemu_ios_skin_clear(void);
void xemu_ios_skin_set_image(int id, const void *pixels, int width,
                             int height, int stride, float x, float y,
                             float w, float h);
void xemu_ios_skin_set_state(int id, float alpha, float scale, float tx,
                             float ty);
/* For the renderer: the layers, locked until xemu_ios_skin_unlock */
const XemuSkinLayer *xemu_ios_skin_lock(bool *enabled, uint64_t *image_gen);
void xemu_ios_skin_unlock(void);

/* The region in pixels of a target_width x target_height drawable, if set */
bool xemu_ios_display_region(double target_width, double target_height,
                             double *x, double *y, double *width,
                             double *height);

#ifdef __cplusplus
}
#endif

#endif
