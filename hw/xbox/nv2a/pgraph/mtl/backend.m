/*
 * Geforce NV2A PGRAPH Metal Renderer: Metal backend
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
#include <string.h>
#include <unistd.h>

#include "backend.h"

#define CHANNEL_MASKS 16

static NSString *const shader_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VSOut { float4 position [[position]]; float2 uv; };\n"
     "vertex VSOut fullscreen_vs(uint vid [[vertex_id]]) {\n"
     "    float2 uv = float2((vid << 1) & 2, vid & 2);\n"
     "    VSOut out;\n"
     "    out.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
     "    out.uv = uv;\n"
     "    return out;\n"
     "}\n"
     "fragment float4 fill_fs(constant float4 &color [[buffer(0)]]) {\n"
     "    return color;\n"
     "}\n"
     "fragment float4 display_fs(VSOut in [[stage_in]],\n"
     "                           texture2d<float> image [[texture(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    return float4(image.sample(s, in.uv).rgb, 1.0);\n"
     "}\n";

struct MtlShader {
    id<MTLFunction> function;
};

struct MtlImage {
    id<MTLTexture> texture;
    MtlImageFormat format;
    unsigned int width, height;
};

struct MtlBackend {
    CAMetalLayer *layer;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLBuffer> vram;
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> display_pipeline;
    /* Created on first use */
    id<MTLRenderPipelineState> fill_pipelines[MTL_IMAGE_FORMAT_COUNT]
                                             [CHANNEL_MASKS];
    /* Most recently submitted work not yet waited for */
    id<MTLCommandBuffer> last_commands;
    unsigned int command_errors;
};

static MTLPixelFormat pixel_format(MtlImageFormat format)
{
    switch (format) {
    case MTL_IMAGE_B5G6R5:
        return MTLPixelFormatB5G6R5Unorm;
    case MTL_IMAGE_BGR5A1:
        return MTLPixelFormatBGR5A1Unorm;
    default:
        return MTLPixelFormatBGRA8Unorm;
    }
}

static id<MTLRenderPipelineState> new_pipeline(MtlBackend *backend,
                                               NSString *fragment,
                                               MTLPixelFormat format,
                                               MTLColorWriteMask write_mask)
{
    id<MTLFunction> vs =
        [backend->library newFunctionWithName:@"fullscreen_vs"];
    id<MTLFunction> fs = [backend->library newFunctionWithName:fragment];

    MTLRenderPipelineDescriptor *desc =
        [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    desc.colorAttachments[0].pixelFormat = format;
    desc.colorAttachments[0].writeMask = write_mask;

    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline =
        [backend->device newRenderPipelineStateWithDescriptor:desc
                                                        error:&error];
    if (!pipeline) {
        fprintf(stderr, "xemu_ios: metal: pipeline failed: %s\n",
                error.localizedDescription.UTF8String);
    }

    [desc release];
    [vs release];
    [fs release];
    return pipeline;
}

static id<MTLRenderPipelineState> fill_pipeline(MtlBackend *backend,
                                                MtlImageFormat format,
                                                unsigned int channels)
{
    channels &= MTL_CHANNEL_ALL;

    if (!backend->fill_pipelines[format][channels]) {
        MTLColorWriteMask mask = MTLColorWriteMaskNone;
        if (channels & MTL_CHANNEL_R) {
            mask |= MTLColorWriteMaskRed;
        }
        if (channels & MTL_CHANNEL_G) {
            mask |= MTLColorWriteMaskGreen;
        }
        if (channels & MTL_CHANNEL_B) {
            mask |= MTLColorWriteMaskBlue;
        }
        if (channels & MTL_CHANNEL_A) {
            mask |= MTLColorWriteMaskAlpha;
        }
        backend->fill_pipelines[format][channels] =
            new_pipeline(backend, @"fill_fs", pixel_format(format), mask);
    }

    return backend->fill_pipelines[format][channels];
}

static void wait_for(MtlBackend *backend, id<MTLCommandBuffer> commands)
{
    [commands waitUntilCompleted];

    if (commands.status == MTLCommandBufferStatusError &&
        backend->command_errors++ < 8) {
        fprintf(stderr, "xemu_ios: metal: command buffer failed: %s\n",
                commands.error.localizedDescription.UTF8String);
    }
}

static void submit(MtlBackend *backend, id<MTLCommandBuffer> commands)
{
    [commands commit];
    [backend->last_commands release];
    backend->last_commands = [commands retain];
}

void mtl_backend_wait(MtlBackend *backend)
{
    @autoreleasepool {
        if (backend->last_commands) {
            wait_for(backend, backend->last_commands);
            [backend->last_commands release];
            backend->last_commands = nil;
        }
    }
}

MtlBackend *mtl_backend_create(void *metal_layer, void *vram, size_t vram_size,
                               const char **error)
{
    @autoreleasepool {
        CAMetalLayer *layer = (CAMetalLayer *)metal_layer;

        if (!layer || ![layer isKindOfClass:[CAMetalLayer class]]) {
            *error = "Metal renderer: no CAMetalLayer to present into";
            return NULL;
        }

        size_t page_size = getpagesize();
        if ((uintptr_t)vram % page_size || vram_size % page_size) {
            *error = "Metal renderer: video memory is not page aligned";
            return NULL;
        }

        MtlBackend *backend = calloc(1, sizeof(*backend));
        backend->layer = [layer retain];
        backend->device = MTLCreateSystemDefaultDevice();
        if (!backend->device) {
            *error = "Metal renderer: no Metal device";
            mtl_backend_destroy(backend);
            return NULL;
        }

        backend->queue = [backend->device newCommandQueue];
        backend->vram = [backend->device
            newBufferWithBytesNoCopy:vram
                              length:vram_size
                             options:MTLResourceStorageModeShared
                         deallocator:nil];
        if (!backend->queue || !backend->vram) {
            *error = "Metal renderer: could not set up video memory access";
            mtl_backend_destroy(backend);
            return NULL;
        }

        NSError *compile_error = nil;
        backend->library = [backend->device newLibraryWithSource:shader_source
                                                         options:nil
                                                           error:&compile_error];
        if (backend->library) {
            backend->display_pipeline = new_pipeline(
                backend, @"display_fs", MTLPixelFormatBGRA8Unorm,
                MTLColorWriteMaskAll);
        } else {
            fprintf(stderr, "xemu_ios: metal: shader compile failed: %s\n",
                    compile_error.localizedDescription.UTF8String);
        }
        if (!backend->display_pipeline ||
            !fill_pipeline(backend, MTL_IMAGE_BGRA8, MTL_CHANNEL_ALL)) {
            *error = "Metal renderer: could not build shaders";
            mtl_backend_destroy(backend);
            return NULL;
        }

        layer.device = backend->device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;

        fprintf(stderr, "xemu_ios: metal: device %s, %zu MiB video memory\n",
                backend->device.name.UTF8String, vram_size >> 20);
        return backend;
    }
}

void mtl_backend_destroy(MtlBackend *backend)
{
    if (!backend) {
        return;
    }

    mtl_backend_wait(backend);
    for (int i = 0; i < MTL_IMAGE_FORMAT_COUNT; i++) {
        for (int j = 0; j < CHANNEL_MASKS; j++) {
            [backend->fill_pipelines[i][j] release];
        }
    }
    [backend->display_pipeline release];
    [backend->library release];
    [backend->vram release];
    [backend->queue release];
    [backend->device release];
    [backend->layer release];
    free(backend);
}

MtlImage *mtl_image_create(MtlBackend *backend, MtlImageFormat format,
                           unsigned int width, unsigned int height)
{
    @autoreleasepool {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:pixel_format(format)
                                         width:width
                                        height:height
                                     mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

        id<MTLTexture> texture =
            [backend->device newTextureWithDescriptor:desc];
        if (!texture) {
            return NULL;
        }

        MtlImage *image = calloc(1, sizeof(*image));
        image->texture = texture;
        image->format = format;
        image->width = width;
        image->height = height;
        return image;
    }
}

void mtl_image_destroy(MtlImage *image)
{
    if (!image) {
        return;
    }

    /* Command buffers keep their own references to the texture. */
    [image->texture release];
    free(image);
}

void mtl_image_load(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                    size_t pitch)
{
    @autoreleasepool {
        id<MTLCommandBuffer> commands = [backend->queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:backend->vram
                   sourceOffset:vram_offset
              sourceBytesPerRow:pitch
            sourceBytesPerImage:pitch * image->height
                     sourceSize:MTLSizeMake(image->width, image->height, 1)
                      toTexture:image->texture
               destinationSlice:0
               destinationLevel:0
              destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        submit(backend, commands);
        mtl_backend_wait(backend);
    }
}

void mtl_image_store(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                     size_t pitch)
{
    @autoreleasepool {
        id<MTLCommandBuffer> commands = [backend->queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:image->texture
                      sourceSlice:0
                      sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(image->width, image->height, 1)
                         toBuffer:backend->vram
                destinationOffset:vram_offset
           destinationBytesPerRow:pitch
         destinationBytesPerImage:pitch * image->height];
        [blit endEncoding];
        submit(backend, commands);
        mtl_backend_wait(backend);
    }
}

void mtl_image_clear(MtlBackend *backend, MtlImage *image, unsigned int x,
                     unsigned int y, unsigned int width, unsigned int height,
                     const float rgba[4], unsigned int channels)
{
    @autoreleasepool {
        bool whole = x == 0 && y == 0 && width == image->width &&
                     height == image->height && channels == MTL_CHANNEL_ALL;

        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image->texture;
        pass.colorAttachments[0].loadAction =
            whole ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);

        id<MTLCommandBuffer> commands = [backend->queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:pass];

        id<MTLRenderPipelineState> pipeline =
            whole ? nil : fill_pipeline(backend, image->format, channels);
        if (pipeline) {
            MTLScissorRect scissor = { x, y, width, height };
            [encoder setRenderPipelineState:pipeline];
            [encoder setScissorRect:scissor];
            [encoder setFragmentBytes:rgba length:4 * sizeof(float) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }

        [encoder endEncoding];
        submit(backend, commands);
    }
}

MtlShader *mtl_shader_create(MtlBackend *backend, const char *msl, char *error,
                             size_t error_size)
{
    @autoreleasepool {
        MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
        /* Guest shaders depend on infinities and NaNs behaving */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        options.fastMathEnabled = NO;
#pragma clang diagnostic pop

        NSError *compile_error = nil;
        id<MTLLibrary> library = [backend->device
            newLibraryWithSource:[NSString stringWithUTF8String:msl]
                         options:options
                           error:&compile_error];
        [options release];

        id<MTLFunction> function = [library newFunctionWithName:@"main0"];
        [library release];

        if (!function) {
            snprintf(error, error_size, "%s",
                     compile_error ?
                         compile_error.localizedDescription.UTF8String :
                         "no entry point");
            return NULL;
        }

        MtlShader *shader = calloc(1, sizeof(*shader));
        shader->function = function;
        return shader;
    }
}

void mtl_shader_destroy(MtlShader *shader)
{
    if (!shader) {
        return;
    }

    [shader->function release];
    free(shader);
}

bool mtl_shader_link_check(MtlBackend *backend, MtlShader *vertex,
                           MtlShader *fragment, unsigned int float_attrs,
                           unsigned int int_attrs, char *error,
                           size_t error_size)
{
    @autoreleasepool {
        MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
        for (unsigned int i = 0; i < 16; i++) {
            bool is_int = int_attrs & (1u << i);
            if (!is_int && !(float_attrs & (1u << i))) {
                continue;
            }
            layout.attributes[i].format =
                is_int ? MTLVertexFormatInt : MTLVertexFormatFloat4;
            layout.attributes[i].offset = 0;
            layout.attributes[i].bufferIndex = i;
            layout.layouts[i].stride = 16;
        }

        MTLRenderPipelineDescriptor *desc =
            [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = vertex->function;
        desc.fragmentFunction = fragment->function;
        desc.vertexDescriptor = layout;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        desc.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;

        NSError *link_error = nil;
        id<MTLRenderPipelineState> pipeline =
            [backend->device newRenderPipelineStateWithDescriptor:desc
                                                            error:&link_error];
        [desc release];

        if (!pipeline) {
            snprintf(error, error_size, "%s",
                     link_error.localizedDescription.UTF8String);
            return false;
        }

        [pipeline release];
        return true;
    }
}

static float env_float(const char *name, float fallback, float min, float max)
{
    const char *env = getenv(name);
    if (!env || !*env) {
        return fallback;
    }

    float value = strtof(env, NULL);
    return value < min ? min : value > max ? max : value;
}

/* Same framing as the Vulkan presenter. */
static MTLViewport fit_viewport(double target_width, double target_height,
                                float aspect)
{
    bool landscape = target_width >= target_height;
    float scale = env_float(landscape ? "XEMU_IOS_PRESENTER_LANDSCAPE_SCALE" :
                                        "XEMU_IOS_PRESENTER_PORTRAIT_SCALE",
                            0.96f, 0.1f, 1.0f);
    float align_x = env_float(landscape ?
                                  "XEMU_IOS_PRESENTER_LANDSCAPE_ALIGN_X" :
                                  "XEMU_IOS_PRESENTER_PORTRAIT_ALIGN_X",
                              0.5f, 0.0f, 1.0f);
    float align_y = env_float(landscape ?
                                  "XEMU_IOS_PRESENTER_LANDSCAPE_ALIGN_Y" :
                                  "XEMU_IOS_PRESENTER_PORTRAIT_ALIGN_Y",
                              0.5f, 0.0f, 1.0f);

    double width = target_width * scale;
    double height = width / aspect;
    if (height > target_height * scale) {
        height = target_height * scale;
        width = height * aspect;
    }

    MTLViewport viewport = {
        (target_width - width) * align_x,
        (target_height - height) * align_y,
        width, height, 0.0, 1.0,
    };
    return viewport;
}

bool mtl_backend_present(MtlBackend *backend, MtlImage *image, float aspect,
                         float indicator)
{
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [backend->layer nextDrawable];
        if (!drawable) {
            return false;
        }

        id<MTLTexture> target = drawable.texture;
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        id<MTLCommandBuffer> commands = [backend->queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:pass];

        if (image) {
            [encoder setViewport:fit_viewport(target.width, target.height,
                                              aspect)];
            [encoder setRenderPipelineState:backend->display_pipeline];
            [encoder setFragmentTexture:image->texture atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }

        if (target.width >= 32 && target.height >= 32) {
            float color[4] = { 0.6f * indicator, 0.05f, indicator, 1.0f };
            MTLViewport full = { 0, 0, target.width, target.height, 0, 1 };
            MTLScissorRect square = { 8, 8, 24, 24 };
            [encoder setViewport:full];
            [encoder setScissorRect:square];
            [encoder setRenderPipelineState:fill_pipeline(backend,
                                                          MTL_IMAGE_BGRA8,
                                                          MTL_CHANNEL_ALL)];
            [encoder setFragmentBytes:color length:sizeof(color) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }

        [encoder endEncoding];
        [commands presentDrawable:drawable];
        submit(backend, commands);

        /*
         * One frame in flight: the CPU waits for the GPU, as the Vulkan
         * renderer does. More frames in flight is a later, measured change.
         */
        mtl_backend_wait(backend);
        return true;
    }
}
