/*
 * Geforce NV2A PGRAPH Metal Renderer: CAMetalLayer presentation
 *
 * Built without ARC, like the rest of the Objective-C in this tree.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <stdio.h>
#include <stdlib.h>

#include "presenter.h"

struct MtlPresenter {
    CAMetalLayer *layer;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
};

MtlPresenter *mtl_presenter_create(void *metal_layer, const char **error)
{
    @autoreleasepool {
        CAMetalLayer *layer = (CAMetalLayer *)metal_layer;

        if (!layer || ![layer isKindOfClass:[CAMetalLayer class]]) {
            *error = "Metal renderer: no CAMetalLayer to present into";
            return NULL;
        }

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            *error = "Metal renderer: no Metal device";
            return NULL;
        }

        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) {
            [device release];
            *error = "Metal renderer: could not create a command queue";
            return NULL;
        }

        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;

        MtlPresenter *presenter = calloc(1, sizeof(*presenter));
        presenter->layer = [layer retain];
        presenter->device = device;
        presenter->queue = queue;

        fprintf(stderr, "xemu_ios: metal: device %s\n",
                device.name.UTF8String);
        return presenter;
    }
}

void mtl_presenter_destroy(MtlPresenter *presenter)
{
    if (!presenter) {
        return;
    }

    [presenter->queue release];
    [presenter->device release];
    [presenter->layer release];
    free(presenter);
}

bool mtl_presenter_clear(MtlPresenter *presenter,
                         double red, double green, double blue)
{
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [presenter->layer nextDrawable];
        if (!drawable) {
            return false;
        }

        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(red, green, blue, 1.0);

        id<MTLCommandBuffer> commands = [presenter->queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:pass];
        [encoder endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];

        /*
         * One frame in flight: the CPU waits for the GPU, as the Vulkan
         * renderer does. More frames in flight is a later, measured change.
         */
        [commands waitUntilCompleted];

        return commands.status != MTLCommandBufferStatusError;
    }
}
