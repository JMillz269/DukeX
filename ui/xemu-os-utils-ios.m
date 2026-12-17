/*
 * iOS-specific helpers.
 *
 * Copyright (C) 2026
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include "xemu-os-utils.h"

/*
 * The Metal renderer only ever renders into the drawable, so it keeps the
 * layer framebufferOnly (compressed drawables, cheaper for iOS to composite).
 * The Vulkan presenter needs it off. This was set off every 2 s regardless,
 * undoing the Metal renderer's setting.
 */
static bool g_metal_renderer_presenting;

void xemu_ios_set_metal_renderer_presenting(bool presenting)
{
    g_metal_renderer_presenting = presenting;
}

/*
 * XEMU_IOS_PRESENT_SCALE_CAP: the most pixels per point the presented picture
 * uses (0 = the screen's own scale). The game is drawn at its own size and
 * stretched to the screen, so a lower cap makes the final present pass
 * cheaper and the display hardware does the stretching.
 */
static CGFloat present_pixel_scale(CGFloat screen_scale)
{
    const char *env = getenv("XEMU_IOS_PRESENT_SCALE_CAP");
    double cap = env ? atof(env) : 0.0;
    static double logged = -1.0;
    if (logged != cap) {
        logged = cap;
        fprintf(stderr, "xemu_ios: present scale cap %.2f (screen scale %.2f)\n",
                cap, screen_scale);
    }
    return (cap > 0.0 && cap < screen_scale) ? cap : screen_scale;
}

void xemu_ios_configure_presenter_metal_layer(void *metal_layer)
{
    if (!metal_layer) {
        return;
    }

    CAMetalLayer *layer = (__bridge CAMetalLayer *)metal_layer;
    if (![layer isKindOfClass:[CAMetalLayer class]]) {
        fprintf(stderr,
                "xemu_ios: presenter layer skipped for non-CAMetalLayer object %p\n",
                metal_layer);
        fflush(stderr);
        return;
    }

    CGFloat scale = layer.contentsScale > 0.0 ? layer.contentsScale : 1.0;
    CGRect bounds = layer.bounds;

    layer.opaque = YES;
    if (!g_metal_renderer_presenting) {
        layer.framebufferOnly = NO;
    } else if (!layer.framebufferOnly) {
        layer.framebufferOnly = YES;
    }
    layer.presentsWithTransaction = NO;
    layer.allowsNextDrawableTimeout = YES;
    layer.contentsGravity = kCAGravityResizeAspect;
    layer.contentsScale = scale;

    if (bounds.size.width > 0.0 && bounds.size.height > 0.0) {
        CGFloat pixel_scale = present_pixel_scale(scale);
        layer.drawableSize =
            CGSizeMake(MAX(1.0, bounds.size.width * pixel_scale),
                       MAX(1.0, bounds.size.height * pixel_scale));
    }

    xemu_ios_configure_metal_layer_hud(metal_layer);
}

void xemu_ios_configure_metal_layer_hud(void *metal_layer)
{
    static unsigned int configure_count;

    if (!metal_layer) {
        return;
    }

    CAMetalLayer *layer = (__bridge CAMetalLayer *)metal_layer;
    if (![layer isKindOfClass:[CAMetalLayer class]]) {
        fprintf(stderr,
                "xemu_ios: Metal HUD skipped for non-CAMetalLayer object %p\n",
                metal_layer);
        fflush(stderr);
        return;
    }

    NSDictionary *properties = @{
        @"mode" : @"default",
        @"logging" : @"default",
    };

    layer.developerHUDProperties = properties;
    [[NSUserDefaults standardUserDefaults] setBool:YES
                                            forKey:@"MetalForceHudEnabled"];
    [[NSUserDefaults standardUserDefaults] synchronize];

    configure_count++;
    if (configure_count <= 8 || (configure_count % 120) == 0) {
        id device = layer.device;
        NSString *deviceName =
            [device respondsToSelector:@selector(name)] ? [device name] : nil;
        CGSize drawableSize = layer.drawableSize;
        CGRect bounds = layer.bounds;

        fprintf(stderr,
                "xemu_ios: CAMetalLayer HUD config #%u main_thread=%d"
                " layer=%p device=%s drawable=%.0fx%.0f bounds=%.0fx%.0f"
                " scale=%.2f properties=%s\n",
                configure_count,
                [NSThread isMainThread] ? 1 : 0,
                metal_layer,
                deviceName ? [deviceName UTF8String] : "(nil)",
                drawableSize.width, drawableSize.height,
                bounds.size.width, bounds.size.height,
                layer.contentsScale,
                [[properties description] UTF8String]);
        fflush(stderr);
    }
}

const char *xemu_get_os_info(void)
{
    NSString *version = [[UIDevice currentDevice] systemVersion];
    NSString *model = [[UIDevice currentDevice] model];
    NSString *info = [NSString stringWithFormat:@"%@ %@", model, version];

    return [info UTF8String];
}
