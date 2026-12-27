/*
 * xemu SDL display driver
 *
 * Copyright (c) 2020-2025 Matt Borgerson
 *
 * Based on sdl2.c, sdl2-gl.c
 *
 * Copyright (c) 2003 Fabrice Bellard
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
/* Ported SDL 1.2 code to 2.0 by Dave Airlie. */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/coroutine.h"
#include "qemu-version.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-block.h"
#include "qobject/qdict.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/kbd-state.h"
#include "hw/boards.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "xui/xemu-hud.h"
#include "xemu-input.h"
#include "xemu-settings.h"
#include "xemu-snapshots.h"
#include "xemu-version.h"
#include "xemu-os-utils.h"

#include "data/xemu_64x64.png.h"

#include "hw/xbox/smbus.h" // For eject, drive tray
#include "hw/xbox/nv2a/nv2a.h"
#include "hw/xbox/nv2a/debug_gl.h"
#ifdef CONFIG_IOS
#include "hw/xbox/nv2a/debug.h"
#endif
#include "ui/xemu-notifications.h"

#include <stb_image.h>
#include <locale.h>
#include <math.h>
#ifdef CONFIG_IOS
#define SDL_MAIN_HANDLED 1
#include <SDL3/SDL_main.h>
#include <mach-o/dyld.h>
#endif
#include <SDL3/SDL.h>
#ifdef CONFIG_IOS
#include <SDL3/SDL_metal.h>
#ifdef CONFIG_IOS
#include <CoreFoundation/CoreFoundation.h>
#include "qemu/xemu-ios-exec-stats.h"
#include "xemu-ios-cpu-stats.h"
#include "xemu-ios-frame-lock.h"
#include "xemu-ios-game-qos.h"
#include "xemu-ios-hitch.h"
#include "xemu-ios-tcg-profile.h"
#endif
#endif

#ifdef _WIN32
#include "xui/win32-dxgi-present.h"
#endif

#ifndef DEBUG_XEMU_C
#define DEBUG_XEMU_C 0
#endif

#if DEBUG_XEMU_C
#define DPRINTF(...) fprintf(stderr, __VA_ARGS__)
#else
#define DPRINTF(...)
#endif

static SDL_Window *m_window;

#ifdef CONFIG_IOS
#define IOS_LOG(...) do { \
    fprintf(stderr, "xemu_ios: " __VA_ARGS__); \
    fputc('\n', stderr); \
    fflush(stderr); \
} while (0)

bool xemu_ios_metal_presenter_enabled(void);
/*
 * Counts framebuffer downloads so the GL fallback can skip unchanged uploads.
 * Only the Vulkan renderer counted them, so it stays 0 (filter off) on iOS.
 */
uint64_t xemu_ios_framebuffer_download_generation;
void *xemu_ios_get_metal_layer(void);
void xemu_ios_set_external_metal_layer(void *metal_layer);
void *xemu_ios_copy_external_metal_layer(void);
void xemu_ios_release_metal_layer(void *layer);
void xemu_ios_park(void);
bool xemu_ios_park_complete(void);
bool xemu_ios_can_switch_disc(void);
void xemu_ios_switch_disc(const char *path);
void xemu_ios_request_shutdown(void);
void xemu_ios_destroy_metal_view(void);
typedef void (*XemuIOSGameplayTouchCallback)(void);
typedef void (*XemuIOSGameplayTouchEventCallback)(int phase, int64_t touch_id, float x, float y);
void xemu_ios_set_gameplay_touch_callback(XemuIOSGameplayTouchCallback callback);
void xemu_ios_set_gameplay_touch_event_callback(XemuIOSGameplayTouchEventCallback callback);

bool xemu_ios_metal_presenter_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("XEMU_IOS_NATIVE_METAL_PRESENTER");
        enabled = env && strcmp(env, "0") != 0;
    }

    return enabled;
}

static SDL_MetalView ios_metal_view;
static void *ios_external_metal_layer;
/* Set while no game is shown: the emulated machine is paused and nothing is
 * presented; the render loop only keeps the app's run loop going. */
static bool ios_parked;
static bool ios_park_done; /* machine paused and block devices flushed */
static XemuIOSGameplayTouchCallback ios_gameplay_touch_callback;
static XemuIOSGameplayTouchEventCallback ios_gameplay_touch_event_callback;

enum {
    XEMU_IOS_GAMEPLAY_TOUCH_BEGAN = 0,
    XEMU_IOS_GAMEPLAY_TOUCH_MOVED = 1,
    XEMU_IOS_GAMEPLAY_TOUCH_ENDED = 2,
    XEMU_IOS_GAMEPLAY_TOUCH_CANCELLED = 3,
};

/*
 * The external layer is retained here while it is current, so the GPU
 * thread can take its own reference (xemu_ios_copy_external_metal_layer)
 * without racing the app releasing it.
 */
static QemuMutex ios_layer_lock;
static gsize ios_layer_lock_once;

static void ios_layer_lock_init(void)
{
    if (g_once_init_enter(&ios_layer_lock_once)) {
        qemu_mutex_init(&ios_layer_lock);
        g_once_init_leave(&ios_layer_lock_once, 1);
    }
}

void xemu_ios_set_external_metal_layer(void *metal_layer)
{
    void *old;

    ios_layer_lock_init();
    if (metal_layer) {
        CFRetain(metal_layer);
    }
    qemu_mutex_lock(&ios_layer_lock);
    old = ios_external_metal_layer;
    ios_external_metal_layer = metal_layer;
    qemu_mutex_unlock(&ios_layer_lock);
    if (old) {
        CFRelease(old);
    }
    IOS_LOG("external CAMetalLayer %s %p",
            metal_layer ? "set" : "cleared", metal_layer);
}

/* Returns the current external layer retained (release with CFRelease), or
 * NULL. */
void *xemu_ios_copy_external_metal_layer(void)
{
    void *layer;

    ios_layer_lock_init();
    qemu_mutex_lock(&ios_layer_lock);
    layer = ios_external_metal_layer;
    if (layer) {
        CFRetain(layer);
    }
    qemu_mutex_unlock(&ios_layer_lock);
    return layer;
}

void xemu_ios_release_metal_layer(void *layer)
{
    if (layer) {
        CFRelease(layer);
    }
}

__attribute__((visibility("default")))
void xemu_ios_set_gameplay_touch_callback(XemuIOSGameplayTouchCallback callback)
{
    ios_gameplay_touch_callback = callback;
    IOS_LOG("gameplay touch callback %s", callback ? "set" : "cleared");
}

__attribute__((visibility("default")))
void xemu_ios_set_gameplay_touch_event_callback(XemuIOSGameplayTouchEventCallback callback)
{
    ios_gameplay_touch_event_callback = callback;
    IOS_LOG("gameplay touch event callback %s", callback ? "set" : "cleared");
}

static float xemu_ios_clamp_normalized_touch_coordinate(float value)
{
    if (value < 0.0f) {
        return 0.0f;
    }
    if (value > 1.0f) {
        return 1.0f;
    }
    return value;
}

static void xemu_ios_notify_gameplay_touch(int phase, int64_t touch_id, float x, float y)
{
    if (!xemu_ios_metal_presenter_enabled()) {
        return;
    }

    if (ios_gameplay_touch_event_callback) {
        ios_gameplay_touch_event_callback(
            phase,
            touch_id,
            xemu_ios_clamp_normalized_touch_coordinate(x),
            xemu_ios_clamp_normalized_touch_coordinate(y));
    } else if (ios_gameplay_touch_callback) {
        ios_gameplay_touch_callback();
    }
}

static void xemu_ios_notify_gameplay_finger_touch(SDL_Event *event, int phase)
{
    SDL_TouchFingerEvent *finger = &event->tfinger;
    xemu_ios_notify_gameplay_touch(
        phase,
        (int64_t)finger->fingerID,
        finger->x,
        finger->y);
}

static void xemu_ios_notify_gameplay_mouse_touch(SDL_Event *event, int phase)
{
    SDL_MouseButtonEvent *button = &event->button;
    int width = 0;
    int height = 0;
    SDL_Window *window = SDL_GetWindowFromID(button->windowID);

    if (!window) {
        window = m_window;
    }
    if (window) {
        SDL_GetWindowSize(window, &width, &height);
    }
    if (width <= 0) {
        width = 1;
    }
    if (height <= 0) {
        height = 1;
    }

    xemu_ios_notify_gameplay_touch(
        phase,
        0,
        button->x / (float)width,
        button->y / (float)height);
}

static void xemu_ios_notify_gameplay_mouse_motion(SDL_Event *event)
{
    SDL_MouseMotionEvent *motion = &event->motion;
    int width = 0;
    int height = 0;
    SDL_Window *window = SDL_GetWindowFromID(motion->windowID);

    if (!window) {
        window = m_window;
    }
    if (window) {
        SDL_GetWindowSize(window, &width, &height);
    }
    if (width <= 0) {
        width = 1;
    }
    if (height <= 0) {
        height = 1;
    }

    xemu_ios_notify_gameplay_touch(
        XEMU_IOS_GAMEPLAY_TOUCH_MOVED,
        0,
        motion->x / (float)width,
        motion->y / (float)height);
}

__attribute__((visibility("default")))
void xemu_ios_request_shutdown(void)
{
    IOS_LOG("shutdown requested by native overlay");
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

void *xemu_ios_get_metal_layer(void)
{
    if (ios_external_metal_layer) {
        xemu_ios_configure_presenter_metal_layer(ios_external_metal_layer);
        return ios_external_metal_layer;
    }

    if (!m_window) {
        IOS_LOG("Metal layer requested before window creation");
        return NULL;
    }

    if (!ios_metal_view) {
        ios_metal_view = SDL_Metal_CreateView(m_window);
        if (!ios_metal_view) {
            IOS_LOG("SDL_Metal_CreateView failed: %s", SDL_GetError());
            return NULL;
        }
        int window_w = 0;
        int window_h = 0;
        int pixel_w = 0;
        int pixel_h = 0;
        SDL_GetWindowSize(m_window, &window_w, &window_h);
        SDL_GetWindowSizeInPixels(m_window, &pixel_w, &pixel_h);
        IOS_LOG("SDL Metal view created window=%dx%d pixels=%dx%d density=%.2f",
                window_w, window_h, pixel_w, pixel_h,
                SDL_GetWindowPixelDensity(m_window));
    }

    void *layer = SDL_Metal_GetLayer(ios_metal_view);
    if (!layer) {
        IOS_LOG("SDL_Metal_GetLayer failed");
        return NULL;
    }
    xemu_ios_configure_presenter_metal_layer(layer);

    return layer;
}

void xemu_ios_destroy_metal_view(void)
{
    if (!ios_metal_view) {
        return;
    }

    SDL_Metal_DestroyView(ios_metal_view);
    ios_metal_view = NULL;
    IOS_LOG("SDL Metal view destroyed");
}

static void ios_refresh_metal_layer_hud(void)
{
    static uint64_t frame_count;

    frame_count++;
    if (frame_count > 1 && (frame_count % 120) != 0) {
        return;
    }

    void *layer = ios_external_metal_layer;
    if (!layer && ios_metal_view) {
        layer = SDL_Metal_GetLayer(ios_metal_view);
    }
    if (layer) {
        xemu_ios_configure_presenter_metal_layer(layer);
    }
}

static unsigned int ios_coroutine_prime_count(void)
{
    const char *value = getenv("XEMU_IOS_COROUTINE_PRIME_COUNT");
    char *end = NULL;
    unsigned long parsed;

    if (!value || !*value) {
        return 640;
    }

    parsed = strtoul(value, &end, 10);
    if (end == value || parsed > 4096) {
        return 640;
    }

    return (unsigned int)parsed;
}

static void ios_log_gl_error(const char *where)
{
    GLenum err;
    static int log_count;

    while ((err = glGetError()) != GL_NO_ERROR) {
        if (log_count < 96) {
            IOS_LOG("OpenGL ES error after %s: 0x%x", where, err);
        } else if (log_count == 96) {
            IOS_LOG("OpenGL ES error logging suppressed");
        }
        log_count++;
    }
}

#define XEMU_GL_CHECK(where) ios_log_gl_error(where)

static int64_t ios_metal_presenter_frame_interval_ns(void)
{
    static int64_t interval_ns = -1;

    if (interval_ns < 0) {
        const char *env = getenv("XEMU_IOS_PRESENT_FPS");
        char *end = NULL;
        long fps = env && *env ? strtol(env, &end, 10) : 0;

        if (end == env || fps <= 0) {
            interval_ns = 0;
        } else {
            fps = MIN(fps, 120);
            interval_ns = NANOSECONDS_PER_SECOND / fps;
        }
    }

    return interval_ns;
}

/*
 * This loop runs on the main thread, so touches only arrive while its run loop
 * does. Wait inside the run loop rather than asleep. Sleep the last
 * millisecond, where the run loop is not precise enough.
 */
static void ios_presenter_idle_until(int64_t deadline_ns)
{
    const int64_t margin_ns = 1000000;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    while (deadline_ns - now > margin_ns) {
        CFTimeInterval seconds = (deadline_ns - now - margin_ns) / 1e9;
        SInt32 result =
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
        now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (result != kCFRunLoopRunTimedOut) {
            break;
        }
    }
    if (now < deadline_ns) {
        SDL_DelayPrecise(deadline_ns - now);
    }
}

/*
 * Parked (the game library is on screen, no frames): let UIKit run. Its events
 * are handled inside this wait, so waking rarely costs no responsiveness.
 */
static void ios_parked_idle(void)
{
    int64_t start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
    if (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - start < 1000000) {
        /* The run loop returned at once: do not spin. */
        SDL_Delay(10);
    }
}

static void ios_metal_presenter_wait(void)
{
    static int64_t last_frame_ns;
    int64_t interval_ns = ios_metal_presenter_frame_interval_ns();

    if (interval_ns <= 0) {
        return;
    }

    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (last_frame_ns) {
        int64_t next_frame_ns = last_frame_ns + interval_ns;
        if (now < next_frame_ns) {
            ios_presenter_idle_until(next_frame_ns);
            now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        }
    }
    last_frame_ns = now;
}
#else
#define IOS_LOG(...) do { } while (0)
#define XEMU_GL_CHECK(where) assert(glGetError() == GL_NO_ERROR)
#endif

uint64_t vblank_interval_ns = 16666666LL;
bool use_vblank_timer_thread = true;

struct xemu_console {
    DisplayChangeListener dcl;
    DisplaySurface *surface;
    DisplayOptions *opts;
    SDL_Window *real_window;
    int idx;
    int hidden;
    int ignore_hotkeys;
    SDL_GLContext winctx;
    QKbdState *kbd;
#ifdef CONFIG_IOS
    bool surface_dirty;
    uint64_t surface_dirty_generation;
    uint64_t fallback_uploaded_generation;
#endif
};

#ifdef _WIN32
#include "nvapi.h"
// Provide hint to prefer high-performance graphics for hybrid systems
// https://gpuopen.com/learn/amdpowerxpressrequesthighperformance/
__declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 1;
// https://docs.nvidia.com/gameworks/content/technologies/desktop/optimus.htm
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
#endif

static int num_outputs;
static struct xemu_console *scon_list;
static SDL_Surface *guest_sprite_surface;
static int gui_grab; /* if true, all keyboard/mouse events are grabbed */
static bool alt_grab;
static bool ctrl_grab;
static int gui_saved_grab;
static int gui_fullscreen;
static int gui_grab_code = SDL_KMOD_LALT | SDL_KMOD_LCTRL;
static SDL_Cursor *sdl_cursor_normal;
static SDL_Cursor *sdl_cursor_hidden;
static int absolute_enabled;
static int guest_cursor;
static int guest_x, guest_y;
static SDL_Cursor *guest_sprite;
static Notifier mouse_mode_notifier;
static SDL_GLContext m_context;
static QemuSemaphore display_init_sem;
static QemuSemaphore display_shutdown_sem;
static QEMUTimer *vblank_timer;
static QemuThread vblank_thread;
static bool qemu_exiting;
static int exit_status;

void tcg_register_init_ctx(void); // tcg.c

#if DEBUG_XEMU_C
static uint64_t lock_held_acc;
static uint64_t lock_start;
#endif

void xemu_main_loop_lock(void)
{
    qemu_mutex_lock_main_loop();
    bql_lock();
#if DEBUG_XEMU_C
    lock_start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
#endif
}

void xemu_main_loop_unlock(void)
{
#if DEBUG_XEMU_C
    lock_held_acc += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - lock_start;
#endif
    bql_unlock();
    qemu_mutex_unlock_main_loop();
}

SDL_Window *xemu_get_window(void)
{
    return m_window;
}

static struct xemu_console *get_scon_from_window(uint32_t window_id)
{
    int i;
    for (i = 0; i < num_outputs; i++) {
        if (scon_list[i].real_window == SDL_GetWindowFromID(window_id)) {
            return &scon_list[i];
        }
    }
    return NULL;
}

static void window_resize(struct xemu_console *scon)
{
    if (!scon->real_window) {
        return;
    }

    SDL_SetWindowSize(scon->real_window,
                      surface_width(scon->surface),
                      surface_height(scon->surface));
}

static void hide_cursor(struct xemu_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    SDL_HideCursor();
    SDL_SetCursor(sdl_cursor_hidden);

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetWindowRelativeMouseMode(scon->real_window, true);
    }
}

static void show_cursor(struct xemu_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetWindowRelativeMouseMode(scon->real_window, false);
    }

    if (guest_cursor &&
        (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    } else {
        SDL_SetCursor(sdl_cursor_normal);
    }

    SDL_ShowCursor();
}

static void grab_start(struct xemu_console *scon)
{
}

static void grab_end(struct xemu_console *scon)
{
    SDL_SetWindowKeyboardGrab(scon->real_window, false);
    SDL_SetWindowMouseGrab(scon->real_window, false);
    gui_grab = 0;
    show_cursor(scon);
}

static void absolute_mouse_grab(struct xemu_console *scon)
{
    float mouse_x, mouse_y;
    int scr_w, scr_h;
    SDL_GetMouseState(&mouse_x, &mouse_y);
    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (mouse_x > 0 && mouse_x < scr_w - 1 &&
        mouse_y > 0 && mouse_y < scr_h - 1) {
        grab_start(scon);
    }
}

static void mouse_mode_change(Notifier *notify, void *data)
{
    if (qemu_input_is_absolute(scon_list[0].dcl.con)) {
        if (!absolute_enabled) {
            absolute_enabled = 1;
            SDL_SetWindowRelativeMouseMode(scon_list[0].real_window, false);
            absolute_mouse_grab(&scon_list[0]);
        }
    } else if (absolute_enabled) {
        if (!gui_fullscreen) {
            grab_end(&scon_list[0]);
        }
        absolute_enabled = 0;
    }
}

static void send_mouse_event(struct xemu_console *scon, int dx, int dy,
                                 int x, int y, int state)
{
    static uint32_t bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]       = SDL_BUTTON_MASK(SDL_BUTTON_LEFT),
        [INPUT_BUTTON_MIDDLE]     = SDL_BUTTON_MASK(SDL_BUTTON_MIDDLE),
        [INPUT_BUTTON_RIGHT]      = SDL_BUTTON_MASK(SDL_BUTTON_RIGHT),
    };
    static uint32_t prev_state;

    if (prev_state != state) {
        qemu_input_update_buttons(scon->dcl.con, bmap, prev_state, state);
        prev_state = state;
    }

    if (qemu_input_is_absolute(scon->dcl.con)) {
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_X,
                             x, 0, surface_width(scon->surface));
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_Y,
                             y, 0, surface_height(scon->surface));
    } else {
        if (guest_cursor) {
            x -= guest_x;
            y -= guest_y;
            guest_x += x;
            guest_y += y;
            dx = x;
            dy = y;
        }
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_X, dx);
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_Y, dy);
    }
    qemu_input_event_sync();
}

static void set_full_screen(struct xemu_console *scon, bool set)
{
    gui_fullscreen = set;

    if (gui_fullscreen) {
        const SDL_DisplayMode *mode = NULL;
        SDL_DisplayMode **modes = NULL;
        if (g_config.display.window.fullscreen_exclusive) {
            SDL_DisplayID display = SDL_GetDisplayForWindow(scon->real_window);
            if (display) {
                int num_modes = 0;
                modes = SDL_GetFullscreenDisplayModes(display, &num_modes);
                if (modes && num_modes > 0) {
                    // First mode is the highest resolution, typically the native resolution
                    mode = modes[0];
                }
            }
            if (mode) {
                fprintf(stderr, "Selected exclusive fullscreen mode: %dx%d pixel_density=%f refresh_rate=%f\n", mode->w, mode->h, mode->pixel_density, mode->refresh_rate);
            } else {
                fprintf(stderr, "Failed to get fullscreen display mode: %s\n", SDL_GetError());
            }
        }
        SDL_SetWindowFullscreenMode(scon->real_window, mode);
        SDL_free(modes);
        SDL_SetWindowFullscreen(scon->real_window, true);
        gui_saved_grab = gui_grab;
        grab_start(scon);
    } else {
        if (!gui_saved_grab) {
            grab_end(scon);
        }
        SDL_SetWindowFullscreen(scon->real_window, false);
    }
}

static void toggle_full_screen(struct xemu_console *scon)
{
    set_full_screen(scon, !gui_fullscreen);
}

void xemu_toggle_fullscreen(void)
{
    toggle_full_screen(&scon_list[0]);
}

int xemu_is_fullscreen(void)
{
    return gui_fullscreen;
}

static int get_mod_state(void)
{
    SDL_Keymod mod = SDL_GetModState();

    if (alt_grab) {
        return (mod & (gui_grab_code | SDL_KMOD_LSHIFT)) ==
            (gui_grab_code | SDL_KMOD_LSHIFT);
    } else if (ctrl_grab) {
        return (mod & SDL_KMOD_RCTRL) == SDL_KMOD_RCTRL;
    } else {
        return (mod & gui_grab_code) == gui_grab_code;
    }
}

static void process_key(struct xemu_console *scon, SDL_KeyboardEvent *ev)
{
    int qcode;

    if (ev->scancode >= qemu_input_map_usb_to_qcode_len) {
        return;
    }
    qcode = qemu_input_map_usb_to_qcode[ev->scancode];
    qkbd_state_key_event(scon->kbd, qcode, ev->type == SDL_EVENT_KEY_DOWN);
}

static void handle_keydown(SDL_Event *ev)
{
    int win;
    struct xemu_console *scon = get_scon_from_window(ev->key.windowID);
    if (scon == NULL) return;
    int gui_key_modifier_pressed = get_mod_state();
    int gui_keysym = 0;

    if (!scon->ignore_hotkeys && gui_key_modifier_pressed && !ev->key.repeat) {
        switch (ev->key.scancode) {
        case SDL_SCANCODE_2:
        case SDL_SCANCODE_3:
        case SDL_SCANCODE_4:
        case SDL_SCANCODE_5:
        case SDL_SCANCODE_6:
        case SDL_SCANCODE_7:
        case SDL_SCANCODE_8:
        case SDL_SCANCODE_9:
            if (gui_grab) {
                grab_end(scon);
            }

            win = ev->key.scancode - SDL_SCANCODE_1;
            if (win < num_outputs) {
                scon_list[win].hidden = !scon_list[win].hidden;
                if (scon_list[win].real_window) {
                    if (scon_list[win].hidden) {
                        SDL_HideWindow(scon_list[win].real_window);
                    } else {
                        SDL_ShowWindow(scon_list[win].real_window);
                    }
                }
                gui_keysym = 1;
            }
            break;
        case SDL_SCANCODE_F:
            toggle_full_screen(scon);
            gui_keysym = 1;
            break;
        case SDL_SCANCODE_G:
            gui_keysym = 1;
            if (!gui_grab) {
                grab_start(scon);
            } else if (!gui_fullscreen) {
                grab_end(scon);
            }
            break;
        case SDL_SCANCODE_U:
            window_resize(scon);
            gui_keysym = 1;
            break;
        default:
            break;
        }
    }
    if (!gui_keysym) {
        process_key(scon, &ev->key);
    }
}

static void handle_keyup(SDL_Event *ev)
{
    struct xemu_console *scon = get_scon_from_window(ev->key.windowID);
    if (!scon) return;

    scon->ignore_hotkeys = false;
    process_key(scon, &ev->key);
}

static void handle_mousemotion(SDL_Event *ev)
{
    int max_x, max_y;
    struct xemu_console *scon = get_scon_from_window(ev->motion.windowID);

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        int scr_w, scr_h;
        SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
        max_x = scr_w - 1;
        max_y = scr_h - 1;
        if (gui_grab && !gui_fullscreen
            && (ev->motion.x == 0 || ev->motion.y == 0 ||
                ev->motion.x == max_x || ev->motion.y == max_y)) {
            grab_end(scon);
        }
        if (!gui_grab &&
            (ev->motion.x > 0 && ev->motion.x < max_x &&
             ev->motion.y > 0 && ev->motion.y < max_y)) {
            grab_start(scon);
        }
    }
    if (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        send_mouse_event(scon, ev->motion.xrel, ev->motion.yrel,
                             ev->motion.x, ev->motion.y, ev->motion.state);
    }
}

static void handle_mousebutton(SDL_Event *ev)
{
    int buttonstate = SDL_GetMouseState(NULL, NULL);
    SDL_MouseButtonEvent *bev;
    struct xemu_console *scon = get_scon_from_window(ev->button.windowID);

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    bev = &ev->button;
    if (!gui_grab && !qemu_input_is_absolute(scon->dcl.con)) {
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP && bev->button == SDL_BUTTON_LEFT) {
            /* start grabbing all events */
            grab_start(scon);
        }
    } else {
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            buttonstate |= SDL_BUTTON_MASK(bev->button);
        } else {
            buttonstate &= ~SDL_BUTTON_MASK(bev->button);
        }
        send_mouse_event(scon, 0, 0, bev->x, bev->y, buttonstate);
    }
}

static void handle_mousewheel(SDL_Event *ev)
{
    struct xemu_console *scon = get_scon_from_window(ev->wheel.windowID);
    SDL_MouseWheelEvent *wev = &ev->wheel;
    InputButton btn;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (wev->y > 0) {
        btn = INPUT_BUTTON_WHEEL_UP;
    } else if (wev->y < 0) {
        btn = INPUT_BUTTON_WHEEL_DOWN;
    } else {
        return;
    }

    qemu_input_queue_btn(scon->dcl.con, btn, true);
    qemu_input_event_sync();
    qemu_input_queue_btn(scon->dcl.con, btn, false);
    qemu_input_event_sync();
}

static void handle_windowevent(SDL_Event *ev)
{
    struct xemu_console *scon = get_scon_from_window(ev->window.windowID);
    bool allow_close = true;

    if (!scon) {
        return;
    }

    switch (ev->type) {
    case SDL_EVENT_WINDOW_RESIZED:
        {
            QemuUIInfo info;
            memset(&info, 0, sizeof(info));
            info.width = ev->window.data1;
            info.height = ev->window.data2;
            dpy_set_ui_info(scon->dcl.con, &info, true);

            if (!gui_fullscreen) {
                g_config.display.window.last_width = ev->window.data1;
                g_config.display.window.last_height = ev->window.data2;
            }

#ifdef _WIN32
            if (win32_dxgi_present_is_active()) {
                int width;
                int height;
                if (!SDL_GetWindowSizeInPixels(scon->real_window, &width,
                                               &height)) {
                    fprintf(stderr, "SDL_GetWindowSizeInPixels failed "
                                    "responding to resize event.\n");
                } else {
                    win32_dxgi_present_resize(width, height);
                }
            }
#endif
        }
        break;
#ifdef _WIN32
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        if (win32_dxgi_present_is_active()) {
            win32_dxgi_present_resize(ev->window.data1, ev->window.data2);
        }
        break;
#endif

    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_MOUSE_ENTER:
        if (!gui_grab && (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
            absolute_mouse_grab(scon);
        }
        /* If a new console window opened using a hotkey receives the
         * focus, SDL sends another KEYDOWN event to the new window,
         * closing the console window immediately after.
         *
         * Work around this by ignoring further hotkey events until a
         * key is released.
         */
        scon->ignore_hotkeys = get_mod_state();
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (gui_grab && !gui_fullscreen) {
            grab_end(scon);
        }
        break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (qemu_console_is_graphic(scon->dcl.con)) {
            if (scon->opts->has_window_close && !scon->opts->window_close) {
                allow_close = false;
            }
            if (allow_close) {
                shutdown_action = SHUTDOWN_ACTION_POWEROFF;
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            }
        } else {
            SDL_HideWindow(scon->real_window);
            scon->hidden = true;
        }
        break;
    case SDL_EVENT_WINDOW_SHOWN:
        scon->hidden = false;
        break;
    case SDL_EVENT_WINDOW_HIDDEN:
        scon->hidden = true;
        break;
    }
}

static void mouse_warp(DisplayChangeListener *dcl,
                       int x, int y, bool on)
{
    struct xemu_console *scon = container_of(dcl, struct xemu_console, dcl);

    if (!qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (on) {
        if (!guest_cursor) {
            show_cursor(scon);
        }
        if (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
            SDL_SetCursor(guest_sprite);
            if (!qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled) {
                SDL_WarpMouseInWindow(scon->real_window, x, y);
            }
        }
    } else if (gui_grab) {
        hide_cursor(scon);
    }
    guest_cursor = on;
    guest_x = x, guest_y = y;
}

static void mouse_define(DisplayChangeListener *dcl,
                             QEMUCursor *c)
{

    if (guest_sprite) {
        SDL_DestroyCursor(guest_sprite);
    }

    if (guest_sprite_surface) {
        SDL_DestroySurface(guest_sprite_surface);
    }

    guest_sprite_surface =
        SDL_CreateSurfaceFrom(c->width, c->height, SDL_PIXELFORMAT_ARGB8888, c->data, c->width * 4);

    if (!guest_sprite_surface) {
        fprintf(stderr, "Failed to make rgb surface from %p\n", c);
        return;
    }
    guest_sprite = SDL_CreateColorCursor(guest_sprite_surface,
                                         c->hot_x, c->hot_y);
    if (!guest_sprite) {
        fprintf(stderr, "Failed to make color cursor from %p\n", c);
        return;
    }
    if (guest_cursor &&
        (gui_grab || qemu_input_is_absolute(dcl->con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    }
}

#ifdef CONFIG_IOS
static GLuint ios_fallback_texture;
static int ios_fallback_texture_width;
static int ios_fallback_texture_height;
static GLenum ios_fallback_texture_internal_format;
static GLenum ios_fallback_texture_format;
static GLenum ios_fallback_texture_type;

static bool ios_attach_existing_fallback_texture(DisplaySurface *surface)
{
    if (!surface || !ios_fallback_texture ||
        ios_fallback_texture_width != surface_width(surface) ||
        ios_fallback_texture_height != surface_height(surface)) {
        return false;
    }

    surface->texture = ios_fallback_texture;
    surface->texture_width = ios_fallback_texture_width;
    surface->texture_height = ios_fallback_texture_height;
    surface->texture_internal_format = ios_fallback_texture_internal_format;
    surface->texture_format = ios_fallback_texture_format;
    surface->texture_type = ios_fallback_texture_type;
    return true;
}
#endif

static void xb_surface_gl_create_texture(DisplaySurface *surface)
{
    assert(QEMU_IS_ALIGNED(surface_stride(surface), surface_bytes_per_pixel(surface)));

    switch (surface_format(surface)) {
    case PIXMAN_BE_b8g8r8x8:
    case PIXMAN_BE_b8g8r8a8:
        surface->glformat = GL_BGRA_EXT;
        surface->gltype = GL_UNSIGNED_BYTE;
        break;
    case PIXMAN_BE_x8r8g8b8:
    case PIXMAN_BE_a8r8g8b8:
        surface->glformat = GL_RGBA;
        surface->gltype = GL_UNSIGNED_BYTE;
        break;
    case PIXMAN_r5g6b5:
        surface->glformat = GL_RGB;
        surface->gltype = GL_UNSIGNED_SHORT_5_6_5;
        break;
    default:
        g_assert_not_reached();
    }

#ifdef CONFIG_IOS
    bool new_texture = !ios_fallback_texture;
    if (new_texture) {
        glGenTextures(1, &ios_fallback_texture);
        IOS_LOG("fallback framebuffer persistent texture: tex=%u",
                ios_fallback_texture);
    }
    surface->texture = ios_fallback_texture;
#else
    bool new_texture = !surface->texture;
    if (new_texture) {
        glGenTextures(1, &surface->texture);
    }
#endif
    glBindTexture(GL_TEXTURE_2D, surface->texture);
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT,
                  surface_stride(surface) / surface_bytes_per_pixel(surface));
    GLenum internal_format = GL_RGB;
#ifdef CONFIG_IOS
    if (surface->gltype == GL_UNSIGNED_BYTE) {
        internal_format = GL_RGBA;
    }

    static bool logged_upload_format;
    if (!logged_upload_format) {
        IOS_LOG("fallback framebuffer upload: %dx%d stride=%d bpp=%d format=0x%x type=0x%x internal=0x%x",
                surface_width(surface), surface_height(surface),
                surface_stride(surface), surface_bytes_per_pixel(surface),
                surface->glformat, surface->gltype, internal_format);
        logged_upload_format = true;
    }
#endif

#ifdef CONFIG_IOS
    bool can_update_existing =
        !new_texture &&
        ios_fallback_texture_width == surface_width(surface) &&
        ios_fallback_texture_height == surface_height(surface) &&
        ios_fallback_texture_internal_format == internal_format &&
        ios_fallback_texture_format == surface->glformat &&
        ios_fallback_texture_type == surface->gltype;

    if (can_update_existing) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        surface_width(surface),
                        surface_height(surface),
                        surface->glformat, surface->gltype,
                        surface_data(surface));
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, internal_format,
                     surface_width(surface),
                     surface_height(surface),
                     0, surface->glformat, surface->gltype,
                     surface_data(surface));
        ios_fallback_texture_width = surface_width(surface);
        ios_fallback_texture_height = surface_height(surface);
        ios_fallback_texture_internal_format = internal_format;
        ios_fallback_texture_format = surface->glformat;
        ios_fallback_texture_type = surface->gltype;
    }
    surface->texture_width = ios_fallback_texture_width;
    surface->texture_height = ios_fallback_texture_height;
    surface->texture_internal_format = ios_fallback_texture_internal_format;
    surface->texture_format = ios_fallback_texture_format;
    surface->texture_type = ios_fallback_texture_type;
#else
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format,
                 surface_width(surface),
                 surface_height(surface),
                 0, surface->glformat, surface->gltype,
                 surface_data(surface));
#endif
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
}

static bool xb_console_gl_check_format(DisplayChangeListener *dcl,
                                       pixman_format_code_t format)
{
    switch (format) {
    case PIXMAN_BE_b8g8r8x8:
    case PIXMAN_BE_b8g8r8a8:
    case PIXMAN_r5g6b5:
        return true;
    default:
        return false;
    }
}

static void gl_switch(DisplayChangeListener *dcl,
                      DisplaySurface *new_surface)
{
    struct xemu_console *scon = container_of(dcl, struct xemu_console, dcl);
    scon->surface = new_surface;
#ifdef CONFIG_IOS
    scon->surface_dirty = true;
    scon->surface_dirty_generation =
        qatomic_read(&xemu_ios_framebuffer_download_generation);
#endif
}

#ifdef CONFIG_IOS
static void gl_update(DisplayChangeListener *dcl, int x, int y, int w, int h)
{
    struct xemu_console *scon = container_of(dcl, struct xemu_console, dcl);
    scon->surface_dirty = true;
    scon->surface_dirty_generation =
        qatomic_read(&xemu_ios_framebuffer_download_generation);
}
#endif

static float update_avg(float avg, float ms, float r) {
    if (fabs(avg-ms) > 0.25*avg) avg = ms;
    else avg = avg*(1.0-r)+ms*r;
    return avg;
}

static float fps = 1.0;

static void update_fps(void)
{
    static float avg = 1.0;
    static int64_t last_update = 0;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (!last_update) {
        last_update = now;
        return;
    }
    float ms = ((float)(now-last_update)/1000000.0);
    last_update = now;
    avg = update_avg(avg, ms, 0.5);
    fps = 1000.0/avg;
}

#ifdef CONFIG_IOS
static bool ios_render_trace_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("XEMU_IOS_RENDER_TRACE");
        enabled = env && strcmp(env, "0") != 0;
    }

    return enabled;
}

static bool ios_fallback_generation_filter_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("XEMU_IOS_FALLBACK_GENERATION_FILTER");
        enabled = env && strcmp(env, "0") != 0;
    }

    return enabled;
}

static bool ios_skip_gl_finish_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("XEMU_IOS_SKIP_GL_FINISH");
        enabled = env && strcmp(env, "0") != 0;
    }

    return enabled;
}

static void ios_log_render_stats(struct xemu_console *scon, bool used_nv2a_texture,
                                 bool uploaded_fallback_texture, GLuint tex)
{
    static uint64_t last_reported_ms;
    static uint64_t presenter_frames;
    static uint64_t nv2a_texture_frames;
    static uint64_t fallback_frames;
    static uint64_t fallback_upload_frames;

    uint64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    presenter_frames++;
    if (used_nv2a_texture) {
        nv2a_texture_frames++;
    } else {
        fallback_frames++;
        if (uploaded_fallback_texture) {
            fallback_upload_frames++;
        }
    }

    if (!last_reported_ms) {
        last_reported_ms = now_ms;
        return;
    }

    if (now_ms - last_reported_ms < 2000) {
        return;
    }

    unsigned int frame_idx =
        (g_nv2a_stats.frame_ptr + NV2A_PROF_NUM_FRAMES - 1) %
        NV2A_PROF_NUM_FRAMES;
    int mspf = g_nv2a_stats.frame_history[frame_idx].mspf;

    IOS_LOG("render stats: presenter_fps=%.1f nv2a_fps=%u mspf=%d"
            " frames=%" PRIu64 " nv2a_tex=%" PRIu64 " fallback=%" PRIu64
            " fallback_upload=%" PRIu64 " tex=%u surface=%dx%d placeholder=%d"
            " fb_gen=%" PRIu64 " uploaded_gen=%" PRIu64
            " pipeline_gen=%d shader_gen=%d shader_bind=%d tex_upload=%d"
            " surf_upload=%d surf_download=%d queue_submit=%d",
            fps,
            g_nv2a_stats.increment_fps,
            mspf,
            presenter_frames,
            nv2a_texture_frames,
            fallback_frames,
            fallback_upload_frames,
            tex,
            surface_width(scon->surface),
            surface_height(scon->surface),
            surface_is_placeholder(scon->surface),
            qatomic_read(&xemu_ios_framebuffer_download_generation),
            scon->fallback_uploaded_generation,
            nv2a_profile_get_counter_value(NV2A_PROF_PIPELINE_GEN),
            nv2a_profile_get_counter_value(NV2A_PROF_SHADER_GEN),
            nv2a_profile_get_counter_value(NV2A_PROF_SHADER_BIND),
            nv2a_profile_get_counter_value(NV2A_PROF_TEX_UPLOAD),
            nv2a_profile_get_counter_value(NV2A_PROF_SURF_UPLOAD),
            nv2a_profile_get_counter_value(NV2A_PROF_SURF_DOWNLOAD),
            nv2a_profile_get_counter_value(NV2A_PROF_QUEUE_SUBMIT));

    last_reported_ms = now_ms;
    presenter_frames = 0;
    nv2a_texture_frames = 0;
    fallback_frames = 0;
    fallback_upload_frames = 0;
}
#endif

static void process_vblank(struct xemu_console *scon)
{
    assert(bql_locked());

    update_fps();

#if 0
    static uint64_t last_ns = 0;
    uint64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    uint64_t delta_ns = last_ns ? now_ns - last_ns : 0;
    fprintf(stderr, "%s delta_ns=%"PRId64"\n", __func__, delta_ns);
    last_ns = now_ns;
#endif

    graphic_hw_update(scon->dcl.con);
}

static void vblank_timer_callback(void *opaque)
{
    struct xemu_console *scon = (struct xemu_console *)opaque;

    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    process_vblank(scon);
    timer_mod_ns(vblank_timer, now + vblank_interval_ns);
}

#ifdef CONFIG_IOS
/*
 * Sleep until a time of QEMU_CLOCK_REALTIME. SDL_DelayPrecise sleeps 1 ms at
 * a time (~16 wake-ups per vblank) and spins for the rest. iOS may end a sleep
 * late by an eighth of its length, up to ~1 ms, so sleep to a little before
 * the deadline, then for the short rest: ~0.1 ms late, two wake-ups.
 */
static void ios_sleep_until(int64_t deadline_ns)
{
    const int64_t margin_ns = 1250000;

    for (;;) {
        int64_t left = deadline_ns - qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (left <= 0) {
            return;
        }
        if (left > 2 * margin_ns) {
            left -= margin_ns;
        }
        struct timespec ts = { left / NANOSECONDS_PER_SECOND,
                               left % NANOSECONDS_PER_SECOND };
        nanosleep(&ts, NULL);
    }
}
#endif

#ifdef CONFIG_IOS
/* cpus.c */
int xemu_ios_take_long_bql_hold(const char **file, int *line,
                                const char **access);

/*
 * Halo froze for 0.3-0.65 s five times in 14 minutes, picture, sound and touch
 * together (log 1acc6cf0), and nothing said why. This thread wants the main
 * lock 60 times a second, so it notices: either it woke late itself, and the
 * whole app was not running, or it waited for the lock, and this names the
 * code that took it. Call with the lock held.
 */
static void ios_log_freeze(int64_t late_ns, int64_t waited_ns)
{
    static int lines;
    const char *file, *access;
    int line;
    int hold_ms = xemu_ios_take_long_bql_hold(&file, &line, &access);

    if ((late_ns < 50 * SCALE_MS && waited_ns < 50 * SCALE_MS) ||
        ++lines > 200) {
        return;
    }

    time_t now = time(NULL);
    struct tm tm;
    char when[16] = "";
    if (localtime_r(&now, &tm)) {
        strftime(when, sizeof(when), "%H:%M:%S", &tm);
    }
    fprintf(stderr,
            "xemu_ios: freeze: %s woke %d ms late, waited %d ms for the main "
            "lock, longest hold %d ms",
            when, (int)(late_ns / SCALE_MS), (int)(waited_ns / SCALE_MS),
            hold_ms);
    if (hold_ms) {
        const char *name = strrchr(file, '/');
        fprintf(stderr, " by %s:%d", name ? name + 1 : file, line);
        if (access[0]) {
            fprintf(stderr, " (%s)", access);
        }
    }
    fputc('\n', stderr);
}
#endif

#ifdef CONFIG_IOS
/* Look for a late frame this long after the vblank that it was due at */
#define LATE_FRAME_NS (3 * SCALE_MS)
#define LATE_FRAME_LOOK_NS (2 * SCALE_MS)

/* While a frame of the game is late, note what its threads do, for the log */
static void ios_watch_late_frame(int64_t until_ns)
{
    for (;;) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (now + LATE_FRAME_LOOK_NS > until_ns ||
            !xemu_ios_game_qos_is_late() || !xemu_ios_hitch_sample()) {
            return;
        }
        ios_sleep_until(now + LATE_FRAME_LOOK_NS);
    }
}
#endif

static void *vblank_timer_thread(void *opaque)
{
    struct xemu_console *scon = (struct xemu_console *)opaque;
    int64_t next_vblank = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    while (!qatomic_read(&qemu_exiting)) {
#ifdef CONFIG_IOS
        /* Parked (no game on screen, machine paused): no vblanks needed. */
        if (qatomic_read(&ios_parked)) {
            SDL_Delay(100);
            next_vblank = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            continue;
        }
#endif
        // Schedule next vblank at fixed interval (absolute deadline)
        next_vblank += vblank_interval_ns;
#ifdef CONFIG_IOS
        next_vblank += xemu_ios_frame_lock_slew_ns();
        int64_t check =
            xemu_ios_game_qos_vblank(next_vblank, vblank_interval_ns);
        int64_t last_vblank = next_vblank - vblank_interval_ns;
        int64_t until = next_vblank - SCALE_MS;
        if (xemu_ios_game_qos_is_due(last_vblank)) {
            ios_sleep_until(last_vblank + LATE_FRAME_NS);
            ios_watch_late_frame(check ? check : until);
        }
        if (check) {
            ios_sleep_until(check);
            xemu_ios_game_qos_check(next_vblank);
            ios_watch_late_frame(until);
        }
#endif

        // Wait until deadline
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (now < next_vblank) {
#ifdef CONFIG_IOS
            ios_sleep_until(next_vblank);
#else
            SDL_DelayPrecise(next_vblank - now);
#endif
        } else if (now > next_vblank + vblank_interval_ns) {
            // We've fallen behind by more than one frame, reset to avoid
            // rapid-fire catch-up
            next_vblank = now;
        }

        if (!qatomic_read(&qemu_exiting)) {
#ifdef CONFIG_IOS
            int64_t woke = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            xemu_ios_game_qos_before_vblank(next_vblank);
#endif
            xemu_main_loop_lock();
#ifdef CONFIG_IOS
            ios_log_freeze(now < next_vblank ? woke - next_vblank : 0,
                           qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - woke);
#endif
            process_vblank(scon);
            xemu_main_loop_unlock();
        }
    }

    return NULL;
}

#if DEBUG_XEMU_C
static void report_stats(void)
{
    uint64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    static uint64_t last_reported = 0;
    static int num_frames = 0;
    uint64_t delta_ms = now - last_reported;
    num_frames += 1;
    if (delta_ms >= 1000) {
        DPRINTF("[[ ");
        DPRINTF("vblank @%fHz avg", fps);
        DPRINTF(" - bql %"PRId64"ns/iter, %g%% time avg", lock_held_acc/num_frames, (double)lock_held_acc/(double)(delta_ms * 10000.0));
        DPRINTF(" ]]\n");
        lock_held_acc = 0;
        last_reported = now;
        num_frames = 0;
    }
}
#endif

/**
 * Renders the main interface. Usually called from the main thread,
 * but may sometimes be called from another thread.
 */
static void gl_render_frame(struct xemu_console *scon)
{
    static bool rendering;
    if (qatomic_xchg(&rendering, true) || qatomic_read(&qemu_exiting)) {
        return;
    }

    SDL_GL_MakeCurrent(scon->real_window, scon->winctx);

    bool flip_required = false;
    bool release_surface_texture = false;

    /* XXX: Note that this bypasses the usual VGA path in order to quickly
     * get the surface. This is simple and fast, at the cost of accuracy.
     * Ideally, this should go through the VGA code and opportunistically pull
     * the surface like this, but handle the VGA logic as well. For now, just
     * use this fast path to handle the common case.
     *
     * In the event the surface is not found in the surface cache, e.g. when
     * the guest code isn't using HW accelerated rendering, but just blitting
     * to the framebuffer, fall back to the VGA path.
     */
    GLuint tex = nv2a_get_framebuffer_surface();
#ifdef CONFIG_IOS
    bool ios_used_nv2a_texture = tex != 0;
    bool ios_uploaded_fallback_texture = false;
#endif

    /* Held only when a surface was returned; release only then */
    bool nv2a_surface_held = tex != 0;
    XEMU_GL_CHECK("nv2a framebuffer surface lookup");
    ASSERT_NO_GL_ERROR();

    if (tex == 0) {
#ifdef CONFIG_IOS
        static uint64_t ios_fallback_frame_count;
        uint64_t fallback_frame = ++ios_fallback_frame_count;
        if (ios_render_trace_enabled() &&
            (fallback_frame <= 16 || (fallback_frame % 300) == 0)) {
            IOS_LOG("render fallback #%" PRIu64 ": surface=%dx%d placeholder=%d",
                    fallback_frame,
                    surface_width(scon->surface),
                    surface_height(scon->surface),
                    surface_is_placeholder(scon->surface));
        }
#endif
        xemu_main_loop_lock();
#ifdef CONFIG_IOS
        uint64_t framebuffer_generation =
            qatomic_read(&xemu_ios_framebuffer_download_generation);
        bool use_generation_filter =
            framebuffer_generation != 0 &&
            ios_fallback_generation_filter_enabled();
        bool has_fallback_texture =
            scon->surface->texture ||
            ios_attach_existing_fallback_texture(scon->surface);
        bool needs_fallback_upload = !has_fallback_texture;

        if (use_generation_filter) {
            needs_fallback_upload |=
                framebuffer_generation != scon->fallback_uploaded_generation;
        } else {
            needs_fallback_upload |= scon->surface_dirty;
        }

        if (needs_fallback_upload) {
            xb_surface_gl_create_texture(scon->surface);
            if (use_generation_filter) {
                scon->fallback_uploaded_generation = framebuffer_generation;
            }
            scon->surface_dirty = false;
            ios_uploaded_fallback_texture = true;
        } else if (use_generation_filter) {
            scon->surface_dirty = false;
        }
#else
        xb_surface_gl_create_texture(scon->surface);
#endif
        tex = scon->surface->texture;
#ifndef CONFIG_IOS
        /* iOS keeps the fallback texture cached in the surface */
        scon->surface->texture = 0;
        release_surface_texture = true;
#endif
        flip_required = true;
        xemu_main_loop_unlock();
        XEMU_GL_CHECK("fallback framebuffer upload");
#ifdef CONFIG_IOS
    } else {
        static uint64_t ios_nv2a_frame_count;
        uint64_t nv2a_frame = ++ios_nv2a_frame_count;
        if (nv2a_frame <= 16 || (nv2a_frame % 120) == 0) {
            IOS_LOG("render nv2a texture #%" PRIu64 ": tex=%u",
                    nv2a_frame, tex);
        }
#endif
    }

#ifdef CONFIG_IOS
    ios_log_render_stats(scon, ios_used_nv2a_texture,
                         ios_uploaded_fallback_texture, tex);
#endif
#ifdef _WIN32
    if (win32_dxgi_present_is_active()) {
        win32_dxgi_present_begin_frame();
    }
#endif

    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    XEMU_GL_CHECK("backbuffer clear");
    xemu_snapshots_set_framebuffer_texture(tex, flip_required);
    xemu_hud_set_framebuffer_texture(tex, flip_required);

    /* FIXME: Finer locking. Event handlers in segments of the code expect
     * to be running on the main thread with the BQL. For now, acquire the
     * lock and perform rendering, but release before swap to avoid
     * possible lengthy blocking (for vsync).
     */
    xemu_main_loop_lock();
    xemu_hud_update();
    xemu_main_loop_unlock();
    XEMU_GL_CHECK("xemu_hud_update");

    xemu_hud_render();
    XEMU_GL_CHECK("xemu_hud_render");
#ifdef CONFIG_IOS
    if (!ios_skip_gl_finish_enabled()) {
        glFinish();
    }
#else
    glFinish();
#endif
    XEMU_GL_CHECK("glFinish");

    if (release_surface_texture) {
        glDeleteTextures(1, &tex);
        XEMU_GL_CHECK("fallback framebuffer release");
    } else if (nv2a_surface_held) {
        nv2a_release_framebuffer_surface();
    }

#ifdef _WIN32
    if (win32_dxgi_present_is_active()) {
        win32_dxgi_present_end_frame(g_config.display.window.vsync);
    } else {
        static bool warned = false;
        if (!warned) {
            fprintf(stderr,
                    "win32_dxgi present failed or unavailable, falling back to "
                    "SDL_GL_SwapWindow\n");
            warned = true;
        }
        SDL_GL_SwapWindow(scon->real_window);
    }
#else
    SDL_GL_SwapWindow(scon->real_window);
#endif
    XEMU_GL_CHECK("SDL_GL_SwapWindow");
    ASSERT_NO_GL_ERROR();

    qatomic_set(&rendering, false);

#if DEBUG_XEMU_C
    report_stats();
#endif
}

static bool event_watch_callback(void *userdata, SDL_Event *event)
{
    struct xemu_console *scon = (struct xemu_console *)userdata;

#ifdef CONFIG_IOS
    if (xemu_ios_metal_presenter_enabled()) {
        return true;
    }
#endif

    if (event->type == SDL_EVENT_WINDOW_RESIZED) {
#ifdef _WIN32
        if (win32_dxgi_present_is_active()) {
            int width;
            int height;
            if (!SDL_GetWindowSizeInPixels(scon->real_window, &width,
                                           &height)) {
                fprintf(stderr, "SDL_GetWindowSizeInPixels failed "
                                "responding to resize event.\n");
            } else {
                win32_dxgi_present_resize(width, height);
            }
        }
#endif
        gl_render_frame(scon);
    } else if (event->type == SDL_EVENT_WINDOW_EXPOSED) {
        gl_render_frame(scon);
    }

    return true; // Ignored
}

static void poll_events(struct xemu_console *scon)
{
    SDL_Event ev1, *ev = &ev1;
    bool allow_close = true;

    int kbd = 0, mouse = 0;
#ifdef CONFIG_IOS
    if (!xemu_ios_metal_presenter_enabled()) {
        xemu_hud_should_capture_kbd_mouse(&kbd, &mouse);
    }
#else
    xemu_hud_should_capture_kbd_mouse(&kbd, &mouse);
#endif

    while (SDL_PollEvent(ev)) {
        xemu_main_loop_lock();

#ifdef CONFIG_IOS
        if (!xemu_ios_metal_presenter_enabled()) {
            xemu_hud_process_sdl_events(ev);
        }
#else
        // HUD must process events first so that if a controller is detached,
        // a latent rebind request can cancel before the state is freed
        xemu_hud_process_sdl_events(ev);
#endif
        xemu_input_process_sdl_events(ev);

        switch (ev->type) {
        case SDL_EVENT_KEY_DOWN:
            if (kbd) break;
            handle_keydown(ev);
            break;
        case SDL_EVENT_KEY_UP:
            if (kbd) break;
            handle_keyup(ev);
            break;
        case SDL_EVENT_QUIT:
            if (scon->opts->has_window_close && !scon->opts->window_close) {
                allow_close = false;
            }
            if (allow_close) {
                shutdown_action = SHUTDOWN_ACTION_POWEROFF;
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
#ifdef CONFIG_IOS
            xemu_ios_notify_gameplay_mouse_motion(ev);
#endif
            if (mouse) break;
            handle_mousemotion(ev);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
#ifdef CONFIG_IOS
            xemu_ios_notify_gameplay_mouse_touch(
                ev,
                ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN ?
                    XEMU_IOS_GAMEPLAY_TOUCH_BEGAN :
                    XEMU_IOS_GAMEPLAY_TOUCH_ENDED);
#endif
            if (mouse) break;
            handle_mousebutton(ev);
            break;
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_CANCELED:
#ifdef CONFIG_IOS
            xemu_ios_notify_gameplay_finger_touch(
                ev,
                ev->type == SDL_EVENT_FINGER_DOWN ? XEMU_IOS_GAMEPLAY_TOUCH_BEGAN :
                ev->type == SDL_EVENT_FINGER_MOTION ? XEMU_IOS_GAMEPLAY_TOUCH_MOVED :
                ev->type == SDL_EVENT_FINGER_CANCELED ? XEMU_IOS_GAMEPLAY_TOUCH_CANCELLED :
                XEMU_IOS_GAMEPLAY_TOUCH_ENDED);
#endif
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (mouse) break;
            handle_mousewheel(ev);
            break;
        case SDL_EVENT_WINDOW_FIRST ... SDL_EVENT_WINDOW_LAST:
            handle_windowevent(ev);
            break;
        default:
            break;
        }

        xemu_main_loop_unlock();
    }

    xemu_main_loop_lock();
    xemu_input_update_controllers();
    xemu_main_loop_unlock();
}

static void display_very_early_init(DisplayOptions *o)
{
    IOS_LOG("display_very_early_init");

#ifdef __linux__
    /* SDL3 falls back to XWayland on compositors without fifo-v1 [1],
     * breaking HiDPI. Swap may block when occluded, but the BQL is released
     * before swap so emulation is unaffected.
     *
     * [1] https://github.com/libsdl-org/SDL/pull/9383
     */
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
#endif

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "Failed to initialize SDL video subsystem: %s\n",
                SDL_GetError());
        exit(1);
    }
    IOS_LOG("SDL video initialized");

#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR /* only available since SDL 2.0.8 */
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");

#ifdef CONFIG_IOS
    bool use_metal_presenter = xemu_ios_metal_presenter_enabled();
#else
    bool use_metal_presenter = false;
#endif
    if (!use_metal_presenter) {
        // Initialize rendering context
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
#ifdef CONFIG_IOS
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(
            SDL_GL_CONTEXT_PROFILE_MASK,
            SDL_GL_CONTEXT_PROFILE_ES);
#else
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(
            SDL_GL_CONTEXT_PROFILE_MASK,
            SDL_GL_CONTEXT_PROFILE_CORE);
#endif
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    }

    char *title = g_strdup_printf("xemu | v%s"
#ifdef XEMU_DEBUG_BUILD
                                  " Debug"
#endif
                                  , xemu_version);

    // Decide window size
    int min_window_width = 640;
    int min_window_height = 480;
    int window_width = min_window_width;
    int window_height = min_window_height;

    const int res_table[][2] = {
        {640,  480},
        {720,  480},
        {1280, 720},
        {1280, 800},
        {1280, 960},
        {1920, 1080},
        {2560, 1440},
        {2560, 1600},
        {2560, 1920},
        {3840, 2160}
    };

    if (g_config.display.window.startup_size == CONFIG_DISPLAY_WINDOW_STARTUP_SIZE_LAST_USED) {
        window_width  = g_config.display.window.last_width;
        window_height = g_config.display.window.last_height;
    } else {
        window_width  = res_table[g_config.display.window.startup_size-1][0];
        window_height = res_table[g_config.display.window.startup_size-1][1];
    }

    if (window_width < min_window_width) {
        window_width = min_window_width;
    }
    if (window_height < min_window_height) {
        window_height = min_window_height;
    }

    SDL_WindowFlags window_flags = (SDL_WindowFlags)(
        (use_metal_presenter ? SDL_WINDOW_METAL : SDL_WINDOW_OPENGL) |
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
#ifdef CONFIG_IOS
    if (use_metal_presenter) {
        window_flags = (SDL_WindowFlags)(window_flags | SDL_WINDOW_HIDDEN);
        IOS_LOG("native presenter: creating SDL UIKit window hidden from startup");
    }
#endif

    // Create main window
    m_window = SDL_CreateWindow(
        title, window_width, window_height,
        window_flags);
    if (m_window == NULL) {
        fprintf(stderr, "Failed to create main window: %s\n", SDL_GetError());
        SDL_Quit();
        exit(1);
    }
    g_free(title);

#ifdef CONFIG_IOS
    if (use_metal_presenter && !xemu_ios_get_metal_layer()) {
        fprintf(stderr, "Failed to create CAMetalLayer for iOS presenter\n");
        SDL_DestroyWindow(m_window);
        SDL_Quit();
        exit(1);
    }
#endif

    SDL_SetWindowMinimumSize(m_window, min_window_width, min_window_height);

    const SDL_DisplayMode *disp_mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(m_window));
    if (disp_mode && (disp_mode->w < window_width || disp_mode->h < window_height)) {
        SDL_SetWindowSize(m_window, min_window_width, min_window_height);
        SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }

    if (!use_metal_presenter) {
        m_context = SDL_GL_CreateContext(m_window);
    }

#ifndef CONFIG_IOS
    if (m_context != NULL && epoxy_gl_version() < 40) {
        SDL_GL_MakeCurrent(NULL, NULL);
        SDL_GL_DestroyContext(m_context);
        m_context = NULL;
    }
#endif

    if (!use_metal_presenter && m_context == NULL) {
#ifdef CONFIG_IOS
        fprintf(stderr, "Unable to create OpenGL ES context: %s\n",
                SDL_GetError());
#else
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
            "Unable to create OpenGL context",
            "Unable to create OpenGL context. This usually means the\r\n"
            "graphics device on this system does not support OpenGL 4.0.\r\n"
            "\r\n"
            "xemu cannot continue and will now exit.",
            m_window);
#endif
        SDL_DestroyWindow(m_window);
        SDL_Quit();
        exit(1);
    }

    int width, height, channels = 0;
    stbi_set_flip_vertically_on_load(0);
    unsigned char *icon_data = stbi_load_from_memory(xemu_64x64_data, xemu_64x64_size, &width, &height, &channels, 4);
    if (icon_data) {
        SDL_Surface *icon = SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32, icon_data, width*4);
        if (icon) {
            SDL_SetWindowIcon(m_window, icon);
        }
        // Note: Retaining the memory allocated by stbi_load. It's used in place
        // by the SDL surface.
    }

    fprintf(stderr, "CPU: %s\n", xemu_get_cpu_info());
    fprintf(stderr, "OS_Version: %s\n", xemu_get_os_info());
    if (!use_metal_presenter) {
        fprintf(stderr, "GL_VENDOR: %s\n", glGetString(GL_VENDOR));
        fprintf(stderr, "GL_RENDERER: %s\n", glGetString(GL_RENDERER));
        fprintf(stderr, "GL_VERSION: %s\n", glGetString(GL_VERSION));
        fprintf(stderr, "GL_SHADING_LANGUAGE_VERSION: %s\n", glGetString(GL_SHADING_LANGUAGE_VERSION));
    } else {
        IOS_LOG("using CAMetalLayer presenter");
    }

    // Initialize offscreen rendering context now
    nv2a_context_init();
    if (!use_metal_presenter) {
        SDL_GL_MakeCurrent(NULL, NULL);
    }
}

static void display_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_XEMU);
#ifdef CONFIG_IOS
    if (xemu_ios_metal_presenter_enabled()) {
        display_opengl = 0;
        return;
    }
#endif
    display_opengl = 1;

    SDL_GL_MakeCurrent(m_window, m_context);
    SDL_GL_SetSwapInterval(g_config.display.window.vsync ? 1 : 0);
#ifdef _WIN32
    win32_dxgi_present_init(m_window);
#endif
    xemu_hud_init(m_window, m_context);
}

static const DisplayChangeListenerOps dcl_gl_ops = {
    .dpy_name                = "xemu-gl",
    .dpy_gfx_switch          = gl_switch,
#ifdef CONFIG_IOS
    .dpy_gfx_update          = gl_update,
#endif
    .dpy_gfx_check_format    = xb_console_gl_check_format,
    .dpy_mouse_set           = mouse_warp,
    .dpy_cursor_define       = mouse_define,
};

static void display_init(DisplayState *ds, DisplayOptions *o)
{
    IOS_LOG("display_init");

    uint8_t data = 0;
    int i;

    assert(o->type == DISPLAY_TYPE_XEMU);
#ifdef CONFIG_IOS
    bool use_metal_presenter = xemu_ios_metal_presenter_enabled();
#else
    bool use_metal_presenter = false;
#endif
    if (!use_metal_presenter) {
        SDL_GL_MakeCurrent(m_window, m_context);
    }

    gui_fullscreen = o->has_full_screen && o->full_screen;
    gui_fullscreen |= g_config.display.window.fullscreen_on_startup;

    num_outputs = 1;
    scon_list = g_new0(struct xemu_console, num_outputs);
    for (i = 0; i < num_outputs; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        assert(con != NULL);
        if (!qemu_console_is_graphic(con) &&
            qemu_console_get_index(con) != 0) {
            scon_list[i].hidden = true;
        }
        scon_list[i].idx = i;
        scon_list[i].opts = o;
        scon_list[i].dcl.ops = &dcl_gl_ops;
        scon_list[i].dcl.con = con;
        scon_list[i].kbd = qkbd_state_init(con);
        register_displaychangelistener(&scon_list[i].dcl);

#if defined(SDL_VIDEO_DRIVER_WINDOWS)
        HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(scon_list[i].real_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        if (hwnd) {
            qemu_console_set_window_id(con, (uintptr_t)hwnd);
        }
#elif defined(SDL_VIDEO_DRIVER_X11)
        Window xwindow = (Window)SDL_GetNumberProperty(SDL_GetWindowProperties(scon_list[i].real_window), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
        if (xwindow) {
            qemu_console_set_window_id(con, xwindow);
        }
#endif
    }

    scon_list[0].real_window = m_window;
    scon_list[0].winctx = m_context;

    mouse_mode_notifier.notify = mouse_mode_change;
    qemu_add_mouse_mode_change_notifier(&mouse_mode_notifier);

    sdl_cursor_hidden = SDL_CreateCursor(&data, &data, 8, 1, 0, 0);
    sdl_cursor_normal = SDL_GetCursor();

    // SDL_PollEvent may block during main window resize or drag operations.
    // Register event watch to handle rendering during these operations.
    if (!use_metal_presenter) {
        SDL_AddEventWatch(event_watch_callback, &scon_list[0]);
    }

    if (use_vblank_timer_thread) {
        qemu_thread_create(&vblank_thread, "vblank-timer", vblank_timer_thread,
                           &scon_list[0], QEMU_THREAD_JOINABLE);
    } else {
        vblank_timer = timer_new_ns(QEMU_CLOCK_REALTIME, vblank_timer_callback, &scon_list[0]);
        timer_mod_ns(vblank_timer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + vblank_interval_ns);
    }

    /* Tell main thread to go ahead and create the app and enter the run loop */
    if (!use_metal_presenter) {
        SDL_GL_MakeCurrent(NULL, NULL);
    }
    qemu_sem_post(&display_init_sem);
}

static void display_finalize(void)
{
    IOS_LOG("display_finalize");

    if (use_vblank_timer_thread) {
        qemu_thread_join(&vblank_thread);
    }

#ifdef CONFIG_IOS
    bool use_metal_presenter = xemu_ios_metal_presenter_enabled();
#else
    bool use_metal_presenter = false;
#endif
    if (!use_metal_presenter) {
        SDL_RemoveEventWatch(event_watch_callback, &scon_list[0]);
#ifdef _WIN32
        win32_dxgi_present_cleanup();
#endif
        SDL_GL_MakeCurrent(NULL, NULL);
        SDL_GL_DestroyContext(m_context);
    }
#ifdef CONFIG_IOS
    if (use_metal_presenter) {
        xemu_ios_destroy_metal_view();
    }
#endif
    SDL_DestroyWindow(m_window);
    SDL_Quit();
}

static QemuDisplay qemu_display_xemu = {
    .type       = DISPLAY_TYPE_XEMU,
    .early_init = display_early_init,
    .init       = display_init,
};

static void register_xemu_display(void)
{
    qemu_display_register(&qemu_display_xemu);
}

type_init(register_xemu_display);

int gArgc;
char **gArgv;

#ifndef CONFIG_IOS
static void *qemu_main(void *opaque)
{
    qemu_init(gArgc, gArgv);
    exit_status = qemu_main_loop();
    qatomic_set(&qemu_exiting, true);
    bql_unlock();
    qemu_mutex_unlock_main_loop();

    qemu_sem_wait(&display_shutdown_sem);
    bql_lock();
    qemu_cleanup(exit_status);
    bql_unlock();

    return NULL;
}
#endif

#ifdef CONFIG_IOS
static void *qemu_main_loop_after_ios_init(void *opaque)
{
    IOS_LOG("qemu_main_loop_after_ios_init: set aio context");
    qemu_set_current_aio_context(qemu_get_aio_context());
    IOS_LOG("qemu_main_loop_after_ios_init: lock");
    qemu_mutex_lock_main_loop();
    bql_lock();

    IOS_LOG("qemu_main_loop_after_ios_init: enter qemu_main_loop");
    exit_status = qemu_main_loop();
    IOS_LOG("qemu_main_loop_after_ios_init: qemu_main_loop returned %d",
            exit_status);
    qatomic_set(&qemu_exiting, true);

    bql_unlock();
    qemu_mutex_unlock_main_loop();

    qemu_sem_wait(&display_shutdown_sem);
    IOS_LOG("qemu_main_loop_after_ios_init: cleanup");
    bql_lock();
    qemu_cleanup(exit_status);
    bql_unlock();

    return NULL;
}
#endif

#ifdef _WIN32
static const wchar_t *get_executable_name(void)
{
    static wchar_t exe_name[MAX_PATH] = { 0 };
    static bool initialized = false;

    if (!initialized) {
        wchar_t full_path[MAX_PATH];
        DWORD length = GetModuleFileNameW(NULL, full_path, MAX_PATH);
        if (length == 0 || length == MAX_PATH) {
            return NULL;
        }

        wchar_t *last_slash = wcsrchr(full_path, L'\\');
        if (last_slash) {
            wcsncpy_s(exe_name, MAX_PATH, last_slash + 1, _TRUNCATE);
        } else {
            wcsncpy_s(exe_name, MAX_PATH, full_path, _TRUNCATE);
        }

        initialized = true;
    }

    return exe_name;
}

static void setup_nvidia_profile(void)
{
    const wchar_t *exe_name = get_executable_name();
    if (exe_name == NULL) {
        fprintf(stderr, "Failed to get current executable name\n");
        return;
    }

    if (nvapi_init()) {
        nvapi_setup_profile((NvApiProfileOpts){
            .profile_name = L"xemu",
            .executable_name = exe_name,
            .threaded_optimization = false,
            .present_method = OGL_CPL_PREFER_DXPRESENT_PREFER_DISABLED,
        });
        nvapi_finalize();
    }
}
#endif

static void init_sdl_app_metadata(void)
{
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "xemu");
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_VERSION_STRING,
                               xemu_version);
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_IDENTIFIER_STRING,
                               "app.xemu.xemu");
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_URL_STRING,
                               "https://xemu.app");
}

#ifdef CONFIG_IOS
#include <execinfo.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

int xemu_ios_main(int argc, char **argv);

static void xemu_ios_fatal_signal_handler(int sig, siginfo_t *info,
                                          void *ucontext)
{
    void *frames[64];
    int frame_count;
#if defined(__aarch64__)
    ucontext_t *uc = (ucontext_t *)ucontext;
    uintptr_t pc = uc ? (uintptr_t)uc->uc_mcontext->__ss.__pc : 0;
    uintptr_t lr = uc ? (uintptr_t)uc->uc_mcontext->__ss.__lr : 0;
#endif

#if defined(__aarch64__)
    dprintf(STDERR_FILENO,
            "\nxemu_ios: fatal signal %d addr=%p code=%d pc=%p lr=%p\n",
            sig, info ? info->si_addr : NULL, info ? info->si_code : 0,
            (void *)pc, (void *)lr);
#else
    (void)ucontext;
    dprintf(STDERR_FILENO,
            "\nxemu_ios: fatal signal %d addr=%p code=%d\n",
            sig, info ? info->si_addr : NULL, info ? info->si_code : 0);
#endif
    frame_count = backtrace(frames, G_N_ELEMENTS(frames));
    backtrace_symbols_fd(frames, frame_count, STDERR_FILENO);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void xemu_ios_install_fatal_signal_handlers(void)
{
    const int signals[] = { SIGABRT, SIGSEGV, SIGILL, SIGFPE, SIGBUS, SIGTRAP };
    struct sigaction action = {
        .sa_sigaction = xemu_ios_fatal_signal_handler,
        .sa_flags = SA_SIGINFO | SA_RESETHAND,
    };

    sigemptyset(&action.sa_mask);
    for (int i = 0; i < G_N_ELEMENTS(signals); i++) {
        sigaction(signals[i], &action, NULL);
    }
}
#endif

#ifdef CONFIG_IOS
__attribute__((visibility("default")))
int xemu_ios_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
    QemuThread thread;

    setlocale(LC_NUMERIC, "C");

#ifdef CONFIG_IOS
    xemu_ios_install_fatal_signal_handlers();
    /* Name threads so the CPU use log can tell them apart */
    qemu_thread_naming(true);
#endif

#ifdef _WIN32
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        // Launched with a console. If stdout and stderr are not associated with
        // an output stream, redirect to parent console.
        if (_fileno(stdout) == -2) {
            freopen("CONOUT$", "w+", stdout);
        }
        if (_fileno(stderr) == -2) {
            freopen("CONOUT$", "w+", stderr);
        }
    } else {
        // Launched without a console. Redirect stdout and stderr to a log file.
        HANDLE logfile = CreateFileA("xemu.log",
            GENERIC_WRITE, FILE_SHARE_WRITE|FILE_SHARE_READ,
            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (logfile != INVALID_HANDLE_VALUE) {
            freopen("xemu.log", "a", stdout);
            freopen("xemu.log", "a", stderr);
        }
    }

    _set_error_mode(_OUT_TO_STDERR);
#endif

    fprintf(stderr, "xemu_version: %s\n", xemu_version);
    fprintf(stderr, "xemu_commit: %s\n", xemu_commit);
    fprintf(stderr, "xemu_date: %s\n", xemu_date);

#ifdef CONFIG_IOS
    SDL_SetMainReady();
    IOS_LOG("SDL main marked ready");
#endif

    init_sdl_app_metadata();

    gArgc = argc;
    gArgv = argv;

    for (int i = 1; i < argc; i++) {
        if (argv[i] && strcmp(argv[i], "-config_path") == 0) {
            argv[i] = NULL;
            if (i < argc - 1 && argv[i+1]) {
                xemu_settings_set_path(argv[i+1]);
                argv[i+1] = NULL;
            }
            break;
        }
    }

    if (!xemu_settings_load()) {
        const char *err_msg = xemu_settings_get_error_message();
        fprintf(stderr, "%s", err_msg);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
            "Failed to load xemu config file", err_msg,
            m_window);
        SDL_Quit();
        exit(1);
    }
    atexit(xemu_settings_save);
    IOS_LOG("settings loaded");

#ifdef _WIN32
    if (g_config.display.setup_nvidia_profile) {
        setup_nvidia_profile();
    }
#endif

    display_very_early_init(NULL);
    IOS_LOG("display very early init complete");

    qemu_sem_init(&display_init_sem, 0);
    qemu_sem_init(&display_shutdown_sem, 0);
#ifdef CONFIG_IOS
    /*
     * UIKit-backed SDL window/context creation must happen on the iOS main
     * thread. qemu_init() synchronously reaches qemu_init_displays(), so run
     * it here, then transfer the QEMU main loop locks to the worker thread.
     */
    /*
     * The sigaltstack coroutine backend creates new stacks by delivering
     * SIGUSR2 to the current thread. Universal.js/StikDebug can intercept that
     * signal once JIT is active, so keep a deeper pre-JIT reserve for the vCPU
     * and block I/O paths.
     */
    xemu_ios_coroutine_prime_global_pool(ios_coroutine_prime_count());
    IOS_LOG("qemu_init: enter");
    qemu_init(gArgc, gArgv);
    IOS_LOG("qemu_init: returned");
    bql_unlock();
    qemu_mutex_unlock_main_loop();
    IOS_LOG("qemu main-loop locks transferred");
    qemu_thread_create(&thread, "qemu_main", qemu_main_loop_after_ios_init,
                       NULL, QEMU_THREAD_JOINABLE);
#else
    qemu_thread_create(&thread, "qemu_main", qemu_main,
                       NULL, QEMU_THREAD_JOINABLE);
#endif
    qemu_sem_wait(&display_init_sem);
    IOS_LOG("display init semaphore received");

    gui_grab = 0;
    if (gui_fullscreen) {
        grab_start(0);
        set_full_screen(&scon_list[0], gui_fullscreen);
    }

    /*
     * FIXME: May want to create a callback mechanism for main QEMU thread
     * to just run functions to avoid TLS bugs and locking issues.
     */
    tcg_register_init_ctx();
#ifndef CONFIG_IOS
    qemu_set_current_aio_context(qemu_get_aio_context());
#endif

    xemu_main_loop_lock();
    xemu_input_init();
    xemu_main_loop_unlock();
    IOS_LOG("input initialized");

    struct xemu_console *scon = &scon_list[0];
    IOS_LOG("enter render loop");
#ifdef CONFIG_IOS
    xemu_ios_profile_main_thread();
#endif
    while (!qatomic_read(&qemu_exiting)) {
        poll_events(scon);
#ifdef CONFIG_IOS
        xemu_ios_cpu_stats_tick();
        if (qatomic_read(&ios_parked)) {
            ios_parked_idle();
            continue;
        }
        if (xemu_ios_metal_presenter_enabled()) {
            ios_refresh_metal_layer_hud();
            nv2a_get_framebuffer_surface();
            nv2a_release_framebuffer_surface();
            ios_metal_presenter_wait();
        } else
#endif
        {
            gl_render_frame(scon);
        }
    }
    IOS_LOG("render loop exited");
    qemu_sem_post(&display_shutdown_sem);
    qemu_thread_join(&thread);
    display_finalize();
    IOS_LOG("xemu_ios_main returning %d", exit_status);
    return exit_status;
}

void xemu_eject_disc(Error **errp)
{
    Error *error = NULL;

    xbox_smc_eject_button();
    xemu_settings_set_string(&g_config.sys.files.dvd_path, "");

    // Xbox software may request that the drive open, but do it now anyway
    qmp_eject("ide0-cd1", NULL, true, false, &error);
    if (error) {
        error_propagate(errp, error);
    }

    xbox_smc_update_tray_state();
}

void xemu_load_disc(const char *path, Error **errp)
{
    Error *error = NULL;

    // Ensure an eject sequence is always triggered so Xbox software reloads
    xbox_smc_eject_button();
    xemu_settings_set_string(&g_config.sys.files.dvd_path, "");

    qmp_blockdev_change_medium("ide0-cd1", NULL, path, "raw", false, false,
                               false, 0, &error);
    if (error) {
        error_propagate(errp, error);
    } else {
        xemu_settings_set_string(&g_config.sys.files.dvd_path, path);
    }

    xbox_smc_update_tray_state();
}

#ifdef CONFIG_IOS
/*
 * Switching games without restarting the app. The core can only be set up
 * once per process, so instead of shutting it down when the player leaves a
 * game, the app parks it (machine paused, nothing presented) and later
 * changes the disc and resets the machine. Both run on the QEMU main loop.
 *
 * The reset has to be like turning the console on, not like the reboot that a
 * title can ask for: that one keeps the RAM and a byte in the SMC, to hand
 * something over to the next title.
 */
static void ios_clear_memory(void)
{
    const size_t size = 64 * KiB;
    g_autofree uint8_t *zeros = g_malloc0(size);

    for (hwaddr addr = 0; addr < current_machine->ram_size; addr += size) {
        address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                            zeros, size);
    }
}

/* No picture for this long after a switch: log what the emulated CPU does */
#define IOS_START_CHECK_MS 4000
static QEMUTimer *ios_start_timer;
static unsigned int ios_start_flips;

static void ios_check_start(void *opaque)
{
    if (qatomic_read(&xemu_ios_guest_flips) == ios_start_flips) {
        IOS_LOG("switch: no picture after %d s", IOS_START_CHECK_MS / 1000);
        xemu_ios_log_cpu();
    }
}

static void ios_park_bh(void *opaque)
{
    if (ios_start_timer) {
        timer_del(ios_start_timer);
    }
    if (runstate_is_running()) {
        /* Also drains and flushes all block devices (the HDD image). */
        vm_stop(RUN_STATE_PAUSED);
    }
    IOS_LOG("parked: machine paused (state %s)",
            RunState_str(runstate_get()));
    qatomic_set(&ios_park_done, true);
}

__attribute__((visibility("default")))
void xemu_ios_park(void)
{
    qatomic_set(&ios_park_done, false);
    qatomic_set(&ios_parked, true);
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ios_park_bh, NULL);
}

/* True once a park request has paused the machine and flushed its disks. */
__attribute__((visibility("default")))
bool xemu_ios_park_complete(void)
{
    return qatomic_read(&ios_park_done);
}

/* Only the Metal renderer can move to a new display layer. */
__attribute__((visibility("default")))
bool xemu_ios_can_switch_disc(void)
{
    return g_config.display.renderer == CONFIG_DISPLAY_RENDERER_METAL;
}

static void ios_switch_disc_bh(void *opaque)
{
    char *path = opaque;
    Error *err = NULL;

    if (runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
    }
    if (path[0]) {
        xemu_load_disc(path, &err);
    } else {
        xemu_eject_disc(&err);
    }
    if (err) {
        IOS_LOG("switch: disc change failed: %s", error_get_pretty(err));
        error_free(err);
    }
    xbox_smc_power_on();
    qemu_system_reset(SHUTDOWN_CAUSE_GUEST_RESET);
    nv2a_power_on();
    /* After the reset, as the GPU writes its surfaces back first */
    ios_clear_memory();
    vm_start();
    IOS_LOG("switch: machine reset with %s", path[0] ? path : "no disc");
    if (!ios_start_timer) {
        ios_start_timer =
            timer_new_ms(QEMU_CLOCK_REALTIME, ios_check_start, NULL);
    }
    ios_start_flips = qatomic_read(&xemu_ios_guest_flips);
    timer_mod(ios_start_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + IOS_START_CHECK_MS);
    g_free(path);
    qatomic_set(&ios_park_done, false);
    qatomic_set(&ios_parked, false);
}

/* path: disc image to insert, or NULL / "" for none (dashboard). */
__attribute__((visibility("default")))
void xemu_ios_switch_disc(const char *path)
{
    IOS_LOG("switch: requested %s", path && path[0] ? path : "no disc");
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ios_switch_disc_bh,
                            g_strdup(path ? path : ""));
}
#endif
