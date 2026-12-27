/*
 * Geforce NV2A PGRAPH Metal Renderer: Metal 4 backend
 *
 * The interface of backend.h on Metal 4 (iOS 26 and later, GPUs that report
 * MTLGPUFamilyMetal4), next to the classic backend in backend.m. A lot of this
 * file is the same code; what differs is how work reaches the GPU:
 *
 *  - Work goes to MTL4CommandQueues. A "lane" is a queue, a shared event that
 *    counts its commits, and command buffers with a command allocator each.
 *    An allocator is reset once the event shows the GPU has finished with it.
 *  - Nothing tracks resource use for us. Buffers and textures sit in one
 *    residency set that is attached to the queues, and an object is only
 *    released after the GPU has finished the work that was submitted while it
 *    was in use (retire/reap below).
 *  - Nothing orders passes for us either: every encoder starts with a full
 *    barrier against the work before it.
 *  - Resources are bound through argument tables holding GPU addresses and
 *    resource IDs. Small constants (setFragmentBytes before) go into an
 *    arena at the end of each ring.
 *
 * Built without ARC, like the rest of the Objective-C in this tree. The GPU
 * pass profiler of the classic backend is not available here.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

/* Needs the iOS 26 SDK; older SDKs get a backend that is never selected */
#if __has_include(<Metal/MTL4CommandQueue.h>)
#import <QuartzCore/CAMetalLayer.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* This backend's functions are mtl4_*; backend-select.c picks one */
#include "backend-names-4.h"
#include "backend.h"
#include "ui/xemu-ios-frame-lock.h"
#include "translate.h"

/* Metal 4 is used behind availability checks; mtl4_backend_supported() gates */
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#pragma clang diagnostic ignored "-Wunguarded-availability"

#define CHANNEL_MASKS 16
#define RING_SIZE (32 * 1024 * 1024)
#define RING_ALIGN 256
/* The end of each ring holds small constants (fill colors, shader params) */
#define CONST_SIZE (1024 * 1024)
#define RING_DRAW_SIZE (RING_SIZE - CONST_SIZE)
/* Command buffers and allocators per lane, reused round robin */
#define LANE_BUFFERS 16
/* Constants for one late present, per command buffer of the present lane */
#define PRESENT_CONST_SLICE (64 * 1024)
/* Room a present needs for the skin quads and the overlay */
#define PRESENT_CONST_NEED (MTL_SKIN_MAX_QUADS * RING_ALIGN + 2 * RING_ALIGN)
/* The largest texture side on the GPUs this runs on */
#define MAX_TEXTURE_SIZE 16384
/*
 * Layers whose drawables stay resident: the current one, and earlier ones the
 * GPU may still be presenting to.
 */
#define MAX_LAYER_SETS 4
/*
 * Frame copies for late presents. A copy is only reused once nothing is still
 * going to show it: the present lane can fall behind the main lane, and a
 * copy overwritten while a present read it showed as coloured blocks.
 */
#define LATE_SLOTS 6
#define SCREEN_TIMES 32 /* Late presents being timed to the screen */
/* The next frame's work waits this long for a present pass to be committed */
#define GATE_NS (4 * NSEC_PER_MSEC)
/*
 * Feedback on a commit wakes a thread, and for the main lane only tells the GPU
 * time and errors for the log. So ask for it in one frame of this many, and in
 * all of them once there was an error. Odd, for games whose work differs from
 * one frame to the next.
 */
#define FEEDBACK_EVERY 7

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
     /* Swizzled layout: the bits of x and y interleaved, as in swizzle.c */
     "struct SwizzleParams { uint offset, width, bpp, mask_x, mask_y; };\n"
     "static uint deposit(uint value, uint mask) {\n"
     "    uint result = 0;\n"
     "    for (; mask; mask &= mask - 1, value >>= 1) {\n"
     "        if (value & 1) result |= mask & -mask;\n"
     "    }\n"
     "    return result;\n"
     "}\n"
     "kernel void swizzle_cs(device const uchar *rows [[buffer(0)]],\n"
     "        device uchar *vram [[buffer(1)]],\n"
     "        constant SwizzleParams &p [[buffer(2)]],\n"
     "        uint2 id [[thread_position_in_grid]]) {\n"
     "    uint from = (id.y * p.width + id.x) * p.bpp;\n"
     "    uint to = p.offset +\n"
     "        (deposit(id.x, p.mask_x) | deposit(id.y, p.mask_y)) * p.bpp;\n"
     "    for (uint i = 0; i < p.bpp; i++) vram[to + i] = rows[from + i];\n"
     "}\n"
     "kernel void unswizzle_cs(device const uchar *vram [[buffer(0)]],\n"
     "        device uchar *rows [[buffer(1)]],\n"
     "        constant SwizzleParams &p [[buffer(2)]],\n"
     "        uint2 id [[thread_position_in_grid]]) {\n"
     "    uint to = (id.y * p.width + id.x) * p.bpp;\n"
     "    uint from = p.offset +\n"
     "        (deposit(id.x, p.mask_x) | deposit(id.y, p.mask_y)) * p.bpp;\n"
     "    for (uint i = 0; i < p.bpp; i++) rows[to + i] = vram[from + i];\n"
     "}\n"
     "vertex float4 depth_fill_vs(uint vid [[vertex_id]],\n"
     "                            constant float &depth [[buffer(0)]]) {\n"
     "    float2 uv = float2((vid << 1) & 2, vid & 2);\n"
     "    return float4(uv * float2(2, -2) + float2(-1, 1), depth, 1);\n"
     "}\n"
     "fragment float4 fill_fs(constant float4 &color [[buffer(0)]]) {\n"
     "    return color;\n"
     "}\n"
     /*
      * Depth as the guest stores it. The buffer holds z / zmax; fixed formats
      * are rounded to integers, float ones (z_format set) are re-encoded as
      * the NV2A's 24-bit (float bits >> 7) or 16-bit ((bits - 2^-7 bias) >>
      * 11) floats, the inverse of convert_f24_to_float / convert_f16_to_float.
      */
     "struct DepthEncoding { uint is_float; float w_scale; };\n"
     /* z / zmax, or w / zmax from what pgraph_glsl_w_depth() describes */
     "float guest_depth(float d, constant DepthEncoding &e) {\n"
     "    return e.w_scale > 0 ? e.w_scale / (d + e.w_scale) : d;\n"
     "}\n"
     "uint z24_of(float d, uint is_float) {\n"
     "    d = saturate(d);\n"
     "    if (is_float == 0) { return uint(rint(d * 16777215.0)); }\n"
     "    uint b = as_type<uint>(d * 1.0e30f);\n"
     "    return min((b + 0x40u) >> 7, 0xffffffu);\n"
     "}\n"
     "uint z16_of(float d, uint is_float) {\n"
     "    d = saturate(d);\n"
     "    if (is_float == 0) { return uint(rint(d * 65535.0)); }\n"
     "    int v = int(as_type<uint>(d * 511.9375f)) - 0x3c000000;\n"
     "    return uint(clamp((v + 0x400) >> 11, 0, 0xffff));\n"
     "}\n"
     /* Depth and stencil as the bytes the guest would find in Z24S8 */
     "fragment float4 depth_pack_fs(VSOut in [[stage_in]],\n"
     "                              depth2d<float> depth [[texture(0)]],\n"
     "                              texture2d<uint> stencil [[texture(1)]],\n"
     "                              constant DepthEncoding &e [[buffer(0)]]) {\n"
     "    uint2 at = uint2(in.position.xy);\n"
     "    uint z = z24_of(guest_depth(depth.read(at), e), e.is_float);\n"
     "    uint s = stencil.read(at).r;\n"
     "    uint4 bytes = uint4((z >> 8) & 0xff, z & 0xff, s, (z >> 16) & 0xff);\n"
     "    return float4(bytes) / 255.0;\n"
     "}\n"
     /* The Z24S8 words themselves */
     "fragment uint4 depth_pack_u32_fs(VSOut in [[stage_in]],\n"
     "                                 depth2d<float> depth [[texture(0)]],\n"
     "                                 texture2d<uint> stencil [[texture(1)]],\n"
     "                                 constant DepthEncoding &e [[buffer(0)]]) {\n"
     "    uint2 at = uint2(in.position.xy);\n"
     "    uint z = z24_of(guest_depth(depth.read(at), e), e.is_float);\n"
     "    return uint4((z << 8) | (stencil.read(at).r & 0xff), 0, 0, 0);\n"
     "}\n"
     /* Z16 words; the R16 unorm target turns n / 65535 back into n */
     "fragment float4 depth_pack_r16_fs(VSOut in [[stage_in]],\n"
     "                                  depth2d<float> depth [[texture(0)]],\n"
     "                                  constant DepthEncoding &e [[buffer(0)]]) {\n"
     "    float d = guest_depth(depth.read(uint2(in.position.xy)), e);\n"
     "    uint z = z16_of(d, e.is_float);\n"
     "    return float4(float(z) / 65535.0, 0, 0, 1);\n"
     "}\n"
     /*
      * Resolution scaling: each destination pixel takes one source pixel,
      * at (x * mul + offset) / div.
      */
     "struct Resample { uint mul; uint add; uint div; };\n"
     "fragment float4 resample_fs(VSOut in [[stage_in]],\n"
     "                            texture2d<float> image [[texture(0)]],\n"
     "                            constant Resample &r [[buffer(0)]]) {\n"
     "    uint2 at = (uint2(in.position.xy) * r.mul + r.add) / r.div;\n"
     "    return image.read(at);\n"
     "}\n"
     /*
      * The same, with 128 added to (or taken from) the bytes of some of the
      * components: two's complement to and from value + 128
      */
     "struct FlipSigns { uint mul; uint add; uint div; uint components; };\n"
     "fragment float4 flip_signs_fs(VSOut in [[stage_in]],\n"
     "                              texture2d<float> image [[texture(0)]],\n"
     "                              constant FlipSigns &p [[buffer(0)]]) {\n"
     "    uint2 at = (uint2(in.position.xy) * p.mul + p.add) / p.div;\n"
     "    float4 c = image.read(at);\n"
     "    float4 flipped = c + select(float4(-128.0 / 255.0),\n"
     "                                float4(128.0 / 255.0), c < 0.5);\n"
     "    uint4 bits = (uint4(p.components) >> uint4(0, 1, 2, 3)) & 1;\n"
     "    return select(c, flipped, bits != 0);\n"
     "}\n"
     "fragment uint4 resample_u32_fs(VSOut in [[stage_in]],\n"
     "                               texture2d<uint> image [[texture(0)]],\n"
     "                               constant Resample &r [[buffer(0)]]) {\n"
     "    uint2 at = (uint2(in.position.xy) * r.mul + r.add) / r.div;\n"
     "    return image.read(at);\n"
     "}\n"
     /* On-screen controls: premultiplied artwork with an opacity */
     "fragment float4 skin_fs(VSOut in [[stage_in]],\n"
     "                        texture2d<float> image [[texture(0)]],\n"
     "                        constant float &alpha [[buffer(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    return image.sample(s, in.uv) * alpha;\n"
     "}\n"
     "fragment float4 display_fs(VSOut in [[stage_in]],\n"
     "                           texture2d<float> image [[texture(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    return float4(image.sample(s, in.uv).rgb, 1.0);\n"
     "}\n"
     /*
      * FXAA: where the four diagonal neighbours differ enough in brightness,
      * blur along the edge they suggest. Run at the frame's own size.
      */
     "fragment float4 fxaa_fs(VSOut in [[stage_in]],\n"
     "                        texture2d<float> image [[texture(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    float2 texel = 1.0 / float2(image.get_width(), image.get_height());\n"
     "    float3 weights = float3(0.299, 0.587, 0.114);\n"
     "    float3 mid = image.sample(s, in.uv).rgb;\n"
     "    float m = dot(mid, weights);\n"
     "    float nw = dot(image.sample(s, in.uv - texel).rgb, weights);\n"
     "    float se = dot(image.sample(s, in.uv + texel).rgb, weights);\n"
     "    float2 across = float2(texel.x, -texel.y);\n"
     "    float ne = dot(image.sample(s, in.uv + across).rgb, weights);\n"
     "    float sw = dot(image.sample(s, in.uv - across).rgb, weights);\n"
     "    float lo = min(m, min(min(nw, ne), min(sw, se)));\n"
     "    float hi = max(m, max(max(nw, ne), max(sw, se)));\n"
     "    if (hi - lo < max(0.0625, hi * 0.125)) {\n"
     "        return float4(mid, 1.0);\n"
     "    }\n"
     "    float2 dir = float2((sw + se) - (nw + ne), (nw + sw) - (ne + se));\n"
     "    float reduce = max((nw + ne + sw + se) / 32.0, 1.0 / 128.0);\n"
     "    dir /= min(abs(dir.x), abs(dir.y)) + reduce;\n"
     "    dir = clamp(dir, -8.0, 8.0) * texel;\n"
     "    float3 tight = 0.5 * (image.sample(s, in.uv - dir / 6.0).rgb +\n"
     "                         image.sample(s, in.uv + dir / 6.0).rgb);\n"
     "    float3 wide = 0.5 * tight +\n"
     "                  0.25 * (image.sample(s, in.uv - dir * 0.5).rgb +\n"
     "                          image.sample(s, in.uv + dir * 0.5).rgb);\n"
     "    float l = dot(wide, weights);\n"
     "    return float4(l < lo || l > hi ? tight : wide, 1.0);\n"
     "}\n"
     /*
      * The frame plus the PVIDEO overlay (MtlOverlay). The video is YUY2 in
      * a GBGR422 texture: sampling gives r = V (Cr), g = Y, b = U (Cb),
      * filtered, then BT.601 studio range to RGB with the coefficients of
      * convert_yuy2_to_rgb (298, 409, 100, 208, 516 / 256). The color key is
      * tested on the unfiltered frame pixel, in the frame's own levels.
      */
     "struct OverlayParams {\n"
     "    float2 in_pos; float2 out_pos; float2 out_size; float2 scale;\n"
     "    float4 key; float4 key_levels; uint color_key; float frame_scale;\n"
     "};\n"
     "fragment float4 display_overlay_fs(VSOut in [[stage_in]],\n"
     "        texture2d<float> image [[texture(0)]],\n"
     "        texture2d<float> video [[texture(1)]],\n"
     "        constant OverlayParams &p [[buffer(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    float2 size = float2(image.get_width(), image.get_height());\n"
     "    float3 color = image.sample(s, in.uv).rgb;\n"
     "    float2 screen = in.uv * size;\n"
     /* The overlay is placed in guest pixels */
     "    float2 rel = screen / p.frame_scale - p.out_pos;\n"
     "    if (any(rel < 0.0) || any(rel > p.out_size)) {\n"
     "        return float4(color, 1.0);\n"
     "    }\n"
     "    if (p.color_key != 0) {\n"
     "        uint2 at = uint2(min(screen, size - 1.0));\n"
     "        float3 px = round(image.read(at).rgb * p.key_levels.rgb);\n"
     "        float3 key = floor(p.key.rgb * p.key_levels.rgb / 255.0);\n"
     "        if (any(px != key)) {\n"
     "            return float4(color, 1.0);\n"
     "        }\n"
     "    }\n"
     "    float2 st = (p.in_pos + rel * p.scale) /\n"
     "                float2(video.get_width(), video.get_height());\n"
     "    float3 yuv = video.sample(s, st).gbr;\n"
     "    float y = yuv.x - 16.0 / 255.0;\n"
     "    float u = yuv.y - 128.0 / 255.0;\n"
     "    float v = yuv.z - 128.0 / 255.0;\n"
     "    float3 rgb = float3(1.1640625 * y + 1.59765625 * v,\n"
     "                        1.1640625 * y - 0.390625 * u - 0.8125 * v,\n"
     "                        1.1640625 * y + 2.015625 * u);\n"
     "    return float4(saturate(rgb), 1.0);\n"
     "}\n";

struct MtlShader {
    id<MTLFunction> function;
};

struct MtlPipeline {
    id<MTLRenderPipelineState> state;
};

struct MtlDepthState {
    id<MTLDepthStencilState> state;
};

struct MtlTexture {
    id<MTLTexture> texture;
    MTLResourceID gpu; /* What an argument table holds for it */
};

struct MtlSampler {
    id<MTLSamplerState> state;
    MTLResourceID gpu;
};

/*
 * A guest pixel position or size in texture pixels. Rounding both edges of a
 * rectangle down keeps neighbouring rectangles edge to edge.
 */
static inline unsigned int scaled(unsigned int guest, unsigned int half_scale)
{
    return guest * half_scale / 2;
}

struct MtlImage {
    id<MTLTexture> texture;
    id<MTLTexture> stencil; /* View of a depth image's stencil plane */
    MtlImageFormat format;
    unsigned int width, height; /* In guest pixels */
    /* Texture pixels per two guest pixels, each way (2: 1x, 3: 1.5x) */
    unsigned int half_scale;
    /*
     * A whole depth/stencil clear not encoded yet (fold_clears): the next
     * draw pass on the image clears it in its load action instead of a
     * pass of its own; anything else first encodes it (resolve_clear).
     */
    bool pending_depth, pending_stencil;
    float pending_depth_value;
    uint32_t pending_stencil_value;
};

/* Constants for the GPU, handed out from the end of a ring or a slice */
typedef struct ConstArena {
    uint8_t *cpu;
    MTLGPUAddress gpu;
    size_t size, offset;
} ConstArena;

static bool arena_alloc(ConstArena *arena, const void *data, size_t size,
                        MTLGPUAddress *address)
{
    size_t at = (arena->offset + RING_ALIGN - 1) & ~(size_t)(RING_ALIGN - 1);

    if (at + size > arena->size) {
        return false;
    }
    memcpy(arena->cpu + at, data, size);
    *address = arena->gpu + at;
    arena->offset = at + size;
    return true;
}

/*
 * A queue with what it takes to feed it. Each commit signals the event with
 * the next number, so "submitted" also says which commits the GPU finished.
 */
typedef struct Lane {
    id<MTL4CommandQueue> queue;
    id<MTLSharedEvent> event;
    uint64_t submitted;
    unsigned int next, open_index;
    id<MTL4CommandBuffer> open; /* Being recorded */
    bool recording;             /* The same, for other threads (atomic) */
    id<MTL4CommandAllocator> allocators[LANE_BUFFERS];
    id<MTL4CommandBuffer> buffers[LANE_BUFFERS];
    uint64_t done_at[LANE_BUFFERS]; /* Event value that frees allocator i */
    /* What encoders of this lane bind through */
    id<MTL4ArgumentTable> vtable, ftable, ctable;
} Lane;

/* An object to release once the GPU is done with the work that used it */
typedef struct Dead {
    id object;
    uint64_t main_tag, present_tag;
    bool in_set; /* Also remove it from the residency set */
} Dead;

/* Encoder state set since the pass began, to skip repeating it */
typedef struct PassState {
    bool viewport_set, scissor_set, cull_set, winding_set, fill_set;
    bool blend_set, stencil_set;
    MTLViewport viewport;
    MTLScissorRect scissor;
    unsigned int cull;
    bool front_ccw, wireframe;
    float blend_color[4];
    unsigned int stencil_ref;
    id<MTLDepthStencilState> depth_state;
    /*
     * What the draw pass put in the argument tables (0: nothing yet). Other
     * passes use the same tables, but only after this one ended.
     */
    MTLGPUAddress vertex_at[MTL_NUM_ATTRIBUTES], vertex_uniforms_at;
    MTLGPUAddress fragment_uniforms_at;
    uint64_t textures[MTL_NUM_TEXTURE_SLOTS], samplers[MTL_NUM_TEXTURE_SLOTS];
    bool texture_set[MTL_NUM_TEXTURE_SLOTS];
} PassState;

struct MtlBackend {
    /*
     * GPU busy time is the union of command buffer GPU spans: they overlap
     * (the next one starts while this one finishes), so a plain sum counted
     * time twice and read over 100%.
     */
    pthread_mutex_t gpu_lock;
    double gpu_last_end;
    bool fold_clears;
    /*
     * Late presents: the frame is copied into one of these on the GPU, and
     * only once that copy is done is a drawable taken and drawn into, on
     * drawable_queue. A drawable is then held for the short present pass
     * plus the time iOS keeps it, not for the whole frame's GPU work too.
     */
    id<MTLTexture> late_textures[LATE_SLOTS];
    unsigned int late_next;
    /* Holds on each copy: being the newest frame, or a present of it (atomic) */
    int late_users[LATE_SLOTS];
    uint64_t late_seq;     /* Latest late present queued (atomic) */
    /*
     * The newest frame asked for, under late_lock. The present thread takes
     * a drawable first and then shows whatever is newest; the present lane
     * waits on the GPU for its copy (ready_value of the main lane), so the
     * wait for a drawable and the wait for the frame overlap.
     */
    pthread_mutex_t late_lock;
    struct {
        id<MTLTexture> frame; /* Retained; nil: blank */
        int slot;             /* -1 without a frame */
        uint64_t ready_value, seq, requested_ns;
        uint64_t gate; /* To open once it is drawn (0: none) */
        float aspect;
        double region[4];
        bool has_region;
        bool repeat; /* Shown before, only the controls are new */
    } late_latest;
    uint64_t late_shown_seq; /* drawable_queue only */
    /* late_latest is the last frame given to present_late (PFIFO thread) */
    bool late_repeatable;
    /*
     * Late presents through a plain Metal command queue (presentDrawable),
     * as the classic backend does: on Metal 4 queues only ~31 presents/s got
     * through at the GPU load where classic managed ~45/s (logs 0cbf9796 vs
     * 7bdc2afe, same spot); with it, ~49/s (log 78027b9f).
     * XEMU_IOS_METAL4_PRESENT_QUEUE=metal4 (setting "Metal 4: Present Path")
     * uses the Metal 4 present lane instead; metal4-done does too, but calls
     * present only once the GPU has finished the present pass.
     */
    id<MTLCommandQueue> legacy_present;
    /* Signaled by direct presents there, for the main lane to wait on */
    id<MTLSharedEvent> legacy_event;
    uint64_t legacy_value;
    bool present_legacy, present_when_done;
    /*
     * With the frame lock, the present pass of a frame goes right after its
     * copy: what the main lane is given next waits at a gate (a value of
     * gate_event) until the pass is done. Behind that work it started up to 12
     * ms late and took 3 ms, not 0.7 (log 27c2536f). gate_open: up to here the
     * CPU has opened them, under gate_lock.
     */
    pthread_mutex_t gate_lock;
    id<MTLSharedEvent> gate_event;
    uint64_t gate_value; /* The last one closed (PFIFO thread) */
    uint64_t gate_open;
    uint64_t gate_drawn; /* The last whose present pass is committed (atomic) */
    unsigned int late_skipped, late_presented; /* atomic */
    unsigned int submit_draws, draws_since_submit, submits;
    bool defer_submit;
    CAMetalLayer *layer;

    /* Late presents wait for drawables here; the lock guards layer changes */
    pthread_mutex_t drawable_lock;
    dispatch_queue_t drawable_queue;

    /*
     * What reached the screen, from each drawable's presented handler
     * (called on a system thread): shown or dropped, and the gaps between
     * shown ones. Guarded by shown_lock.
     */
    pthread_mutex_t shown_lock;
    double last_shown_time;
    MtlShownStats shown;
    id<MTLDevice> device;

    /*
     * The main lane takes everything the emulator does. Late presents go on
     * their own: on the main queue a present waited behind the next frame's
     * draws (~10 ms), missed its refresh, and was replaced by a newer frame.
     */
    Lane main, present;
    /* Runs the blocks of events the GPU reached (queries, late presents) */
    dispatch_queue_t event_queue;
    /* Handlers still to come that use the backend; destroying waits for them */
    int handlers; /* atomic */
    MTLSharedEventListener *listener;
    id<CAMetalDrawable> pending_drawable; /* Rendered to by the open buffer */

    /* Everything the GPU reads or writes, under res_lock */
    pthread_mutex_t res_lock;
    id<MTLResidencySet> resident;
    bool resident_dirty;
    id<MTLResidencySet> layer_sets[MAX_LAYER_SETS]; /* Oldest layer first */
    unsigned int num_layer_sets;
    /* Objects waiting for the GPU, under dead_lock */
    pthread_mutex_t dead_lock;
    Dead *dead;
    unsigned int dead_count, dead_capacity;

    id<MTLBuffer> vram;
    /* Linear rows on their way to or from a swizzled layout */
    id<MTLBuffer> swizzle_scratch;
    id<MTLComputePipelineState> swizzle_pipeline, unswizzle_pipeline;
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> display_pipeline;
    id<MTLRenderPipelineState> skin_pipeline; /* blended, premultiplied */

    /*
     * On-screen controls drawn over the frame in the present pass, so iOS
     * has nothing to composite over the layer. Guarded by skin_lock (the
     * late present draws on drawable_queue).
     */
    pthread_mutex_t skin_lock;
    id<MTLTexture> skin_textures[MTL_SKIN_MAX_QUADS];
    MtlSkinQuad skin_quads[MTL_SKIN_MAX_QUADS];
    unsigned int skin_count;
    id<MTLRenderPipelineState> overlay_pipeline;
    /* Created on first use */
    id<MTLRenderPipelineState> fill_pipelines[MTL_IMAGE_FORMAT_COUNT]
                                             [CHANNEL_MASKS];
    id<MTLRenderPipelineState> depth_fill_pipeline;
    id<MTLRenderPipelineState> depth_pack_pipeline;
    id<MTLRenderPipelineState> depth_pack_u32_pipeline;
    id<MTLRenderPipelineState> depth_pack_r16_pipeline;
    /* Anti-aliasing of the finished frame (NULL: off) */
    id<MTLRenderPipelineState> fxaa_pipeline;
    id<MTLTexture> fxaa_texture; /* For presents without a late copy */
    /* Resolution scaling */
    unsigned int half_scale; /* Of new render targets */
    id<MTLRenderPipelineState> resample_pipelines[MTL_IMAGE_YUY2];
    id<MTLTexture> resample_textures[MTL_IMAGE_YUY2]; /* At guest size */
    id<MTLRenderPipelineState> flip_signs_pipeline;
    id<MTLDepthStencilState> depth_fill_states[4];

    bool supports_bc;
    bool supports_border_color;

    /* Stand-ins for textures that cannot be provided, by MtlSamplerKind */
    id<MTLTexture> dummy_textures[MTL_SAMPLER_CUBE + 1];
    id<MTLSamplerState> dummy_sampler;

    /* Per-draw data; the last CONST_SIZE bytes are the constants arena */
    id<MTLBuffer> ring;
    size_t ring_offset;
    MTLGPUAddress ring_gpu;
    ConstArena consts;
    /* The present lane's constants: one slice per command buffer */
    id<MTLBuffer> present_consts;

    /* With frame ahead: each frame fills its own ring */
    bool frame_ahead;
    id<MTLBuffer> spare_ring;
    uint64_t frame_value; /* Main lane value at the end of the previous frame */

    /* The open draw pass and its targets (an encoder of the main lane) */
    id<MTL4RenderCommandEncoder> pass;
    id<MTLTexture> pass_color, pass_depth;
    id<MTLRenderPipelineState> pass_pipeline;
    float pass_depth_slope;
    PassState state;

    /*
     * Occlusion query slots. The open pass counts into slot pass_query (-1:
     * not counting) for segment pass_segment.
     */
    id<MTLBuffer> visibility;
    /*
     * The slots are a ring. These count slots ever taken, submitted to the
     * GPU, finished by it, and read; finished is also set by event blocks.
     */
    uint64_t queries_taken, queries_submitted, queries_done, queries_read;
    uint64_t frame_queries; /* Submitted by the end of the previous frame */
    void (*query_done)(void *opaque);
    void *query_opaque;
    uint32_t query_segments[MTL_MAX_QUERIES];
    int pass_query;
    uint32_t pass_segment;

    /* GPU time of finished commits, added by feedback handlers */
    uint64_t gpu_ns;
    unsigned int command_errors;
    /*
     * How many frames the feedback on this one's commits of the main lane
     * stands for, 0: do not ask for any. See FEEDBACK_EVERY.
     */
    unsigned int feedback_weight, feedback_frame;
    bool profile_note;

    /* Where the CPU spends time on this backend, logged every 5 s */
    struct {
        uint64_t lane_wait_ns, lane_waits;   /* waiting for a command buffer */
        uint64_t full_wait_ns, full_waits;   /* mtl_backend_wait */
        uint64_t frame_wait_ns, frames;      /* the frame-ahead wait */
        uint64_t res_ns, res_commits;        /* residency set commits */
        uint64_t commit_ns, commits;         /* committing to the queue */
        uint64_t feedback_calls, feedback_zero, errors;
        /* Late presents: from the request to the present thread taking it,
         * and waiting for a drawable there; frames dropped for lack of a
         * free copy */
        uint64_t late_runs, late_start_ns, late_start_max;
        uint64_t late_drawable_ns, late_drawable_max, late_full;
        uint64_t gates_forced;
        /* Present command buffers: commit to GPU start, and GPU span; also
         * split by whether the frame's copy was already done at commit */
        uint64_t present_cbs, present_queue_ns, present_queue_max;
        uint64_t present_gpu_ns;
        uint64_t present_done_cbs, present_done_ns, present_done_max;
        uint64_t present_pending_max;
        /* From the GPU finishing a present pass to its frame on screen */
        uint64_t to_screen_count, to_screen_ns, to_screen_max;
        double last_report;
    } stats; /* Fields are added to from several threads: atomics */

    /*
     * Late presents whose GPU end and on-screen times are still coming in,
     * in either order; seq 0 is unused. Guarded by shown_lock.
     */
    struct {
        uint64_t seq;
        double flip; /* Of the guest, 0: not known */
        double gpu_end, handed_over, shown;
        bool repeat; /* The frame was shown before */
    } screen_times[SCREEN_TIMES];
    uint64_t screen_seq;
};

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

#define STAT_ADD(backend, field, value) \
    __atomic_fetch_add(&(backend)->stats.field, (value), __ATOMIC_RELAXED)

static void stat_max(uint64_t *field, uint64_t value)
{
    uint64_t old = __atomic_load_n(field, __ATOMIC_RELAXED);

    while (value > old &&
           !__atomic_compare_exchange_n(field, &old, value, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

/* Images, textures and the like are destroyed without a backend argument */
static MtlBackend *g_backend;

/* Around every block Metal calls later: enter when it is handed over */
static void handler_enter(MtlBackend *backend)
{
    __atomic_add_fetch(&backend->handlers, 1, __ATOMIC_RELAXED);
}

/* Last thing in the block: the backend may be gone right after */
static void handler_leave(MtlBackend *backend)
{
    __atomic_sub_fetch(&backend->handlers, 1, __ATOMIC_RELEASE);
}

/*
 * Let the main lane past this gate and all before it. The GPU may signal an
 * older one after this; its completed handler then calls this again, so the
 * main lane is never left waiting.
 */
static void open_gate(MtlBackend *backend, uint64_t gate)
{
    pthread_mutex_lock(&backend->gate_lock);
    backend->gate_open = MAX(backend->gate_open, gate);
    if (backend->gate_event.signaledValue < backend->gate_open) {
        backend->gate_event.signaledValue = backend->gate_open;
    }
    pthread_mutex_unlock(&backend->gate_lock);
}

static MTLPixelFormat pixel_format(MtlImageFormat format)
{
    switch (format) {
    case MTL_IMAGE_B5G6R5:
        return MTLPixelFormatB5G6R5Unorm;
    case MTL_IMAGE_BGR5A1:
        return MTLPixelFormatBGR5A1Unorm;
    case MTL_IMAGE_DEPTH_STENCIL:
        return MTLPixelFormatDepth32Float_Stencil8;
    case MTL_IMAGE_R32_UINT:
        return MTLPixelFormatR32Uint;
    case MTL_IMAGE_R16:
        return MTLPixelFormatR16Unorm;
    case MTL_IMAGE_YUY2:
        return MTLPixelFormatGBGR422;
    default:
        return MTLPixelFormatBGRA8Unorm;
    }
}

static id<MTLRenderPipelineState> new_skin_pipeline(MtlBackend *backend)
{
    id<MTLFunction> vs =
        [backend->library newFunctionWithName:@"fullscreen_vs"];
    id<MTLFunction> fs = [backend->library newFunctionWithName:@"skin_fs"];
    if (!vs || !fs) {
        [vs release];
        [fs release];
        return nil;
    }

    MTLRenderPipelineDescriptor *desc =
        [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
    color.pixelFormat = MTLPixelFormatBGRA8Unorm;
    color.blendingEnabled = YES;
    color.rgbBlendOperation = MTLBlendOperationAdd;
    color.alphaBlendOperation = MTLBlendOperationAdd;
    color.sourceRGBBlendFactor = MTLBlendFactorOne;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline =
        [backend->device newRenderPipelineStateWithDescriptor:desc
                                                        error:&error];
    if (!pipeline) {
        fprintf(stderr, "xemu_ios: metal: skin pipeline failed: %s\n",
                error.localizedDescription.UTF8String);
    }
    [desc release];
    [vs release];
    [fs release];
    return pipeline;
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

static void note_presented(MtlBackend *backend, double time)
{
    pthread_mutex_lock(&backend->shown_lock);
    if (time <= 0.0) {
        backend->shown.dropped++;
    } else {
        backend->shown.shown++;
        if (backend->last_shown_time > 0.0) {
            double gap_ms = (time - backend->last_shown_time) * 1000.0;
            int bucket = gap_ms < 12.0 ? 0 : gap_ms < 20.0 ? 1 :
                         gap_ms < 28.0 ? 2 : gap_ms < 36.0 ? 3 :
                         gap_ms < 60.0 ? 4 : 5;
            backend->shown.gaps[bucket]++;
            if (gap_ms > backend->shown.max_gap_ms) {
                backend->shown.max_gap_ms = gap_ms;
            }
        }
        backend->last_shown_time = time;
    }
    pthread_mutex_unlock(&backend->shown_lock);
}

void mtl_backend_take_shown_stats(MtlBackend *backend, MtlShownStats *out)
{
    pthread_mutex_lock(&backend->shown_lock);
    *out = backend->shown;
    memset(&backend->shown, 0, sizeof(backend->shown));
    pthread_mutex_unlock(&backend->shown_lock);
}

uint64_t mtl_backend_take_gpu_ns(MtlBackend *backend)
{
    return __atomic_exchange_n(&backend->gpu_ns, 0, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* Residency and deferred release                                      */
/* ------------------------------------------------------------------ */

static void res_add(MtlBackend *backend, id<MTLAllocation> allocation)
{
    if (!allocation) {
        return;
    }
    pthread_mutex_lock(&backend->res_lock);
    [backend->resident addAllocation:allocation];
    backend->resident_dirty = true;
    pthread_mutex_unlock(&backend->res_lock);
}

/* Before a commit: make additions and removals take effect */
static void res_sync(MtlBackend *backend)
{
    pthread_mutex_lock(&backend->res_lock);
    if (backend->resident_dirty) {
        uint64_t start = now_ns();

        [backend->resident commit];
        backend->resident_dirty = false;
        STAT_ADD(backend, res_ns, now_ns() - start);
        STAT_ADD(backend, res_commits, 1);
    }
    pthread_mutex_unlock(&backend->res_lock);
}

static uint64_t lane_submitted(Lane *lane)
{
    return __atomic_load_n(&lane->submitted, __ATOMIC_ACQUIRE);
}

/*
 * The event value after which nothing recorded so far is in use anymore. The
 * lane may be committing on another thread, which raises submitted before it
 * clears recording: read in the other order, one of them has the new value.
 */
static uint64_t lane_tag(Lane *lane)
{
    bool recording = __atomic_load_n(&lane->recording, __ATOMIC_ACQUIRE);

    return lane_submitted(lane) + (recording ? 1 : 0);
}

/*
 * Give up a reference (and the residency of a buffer or texture) once the GPU
 * has finished everything submitted so far, and what is being recorded now.
 * Metal 4 command buffers do not keep their resources alive.
 */
static void retire(MtlBackend *backend, id object, bool in_set)
{
    if (!object) {
        return;
    }

    uint64_t main_tag = lane_tag(&backend->main);
    uint64_t present_tag = lane_tag(&backend->present);

    pthread_mutex_lock(&backend->dead_lock);
    if (backend->dead_count == backend->dead_capacity) {
        backend->dead_capacity = backend->dead_capacity ?
                                     backend->dead_capacity * 2 : 256;
        backend->dead = realloc(backend->dead, backend->dead_capacity *
                                                   sizeof(*backend->dead));
    }
    backend->dead[backend->dead_count++] = (Dead){
        object, main_tag, present_tag, in_set,
    };
    pthread_mutex_unlock(&backend->dead_lock);
}

/* Release what the GPU is done with */
static void reap(MtlBackend *backend)
{
    uint64_t main_done = backend->main.event.signaledValue;
    uint64_t present_done = backend->present.event.signaledValue;
    id *free_now = NULL;
    unsigned int count = 0;

    pthread_mutex_lock(&backend->dead_lock);
    unsigned int keep = 0;
    for (unsigned int i = 0; i < backend->dead_count; i++) {
        Dead *dead = &backend->dead[i];
        if (dead->main_tag <= main_done && dead->present_tag <= present_done) {
            if (!free_now) {
                free_now = malloc(backend->dead_count * sizeof(*free_now));
            }
            if (dead->in_set) {
                pthread_mutex_lock(&backend->res_lock);
                [backend->resident removeAllocation:(id<MTLAllocation>)
                                                        dead->object];
                backend->resident_dirty = true;
                pthread_mutex_unlock(&backend->res_lock);
            }
            free_now[count++] = dead->object;
        } else {
            backend->dead[keep++] = *dead;
        }
    }
    backend->dead_count = keep;
    pthread_mutex_unlock(&backend->dead_lock);

    for (unsigned int i = 0; i < count; i++) {
        [free_now[i] release];
    }
    free(free_now);
}

/* ------------------------------------------------------------------ */
/* Lanes                                                               */
/* ------------------------------------------------------------------ */

static MTL4ArgumentTableDescriptor *table_descriptor(NSUInteger buffers,
                                                     NSUInteger textures,
                                                     NSUInteger samplers)
{
    MTL4ArgumentTableDescriptor *desc =
        [[[MTL4ArgumentTableDescriptor alloc] init] autorelease];
    desc.maxBufferBindCount = buffers;
    desc.maxTextureBindCount = textures;
    desc.maxSamplerStateBindCount = samplers;
    /* A slot nothing was bound to reads as nil, not leftover memory */
    desc.initializeBindings = YES;
    return desc;
}

static bool lane_create(MtlBackend *backend, Lane *lane)
{
    id<MTLDevice> device = backend->device;
    NSError *error = nil;

    lane->queue = [device newMTL4CommandQueue];
    lane->event = [device newSharedEvent];
    for (int i = 0; i < LANE_BUFFERS; i++) {
        lane->allocators[i] = [device newCommandAllocator];
        lane->buffers[i] = [device newCommandBuffer];
        if (!lane->allocators[i] || !lane->buffers[i]) {
            return false;
        }
    }
    /* Vertex: attributes 0 to 15 and the uniforms. Fragment: uniforms, textures */
    lane->vtable = [device
        newArgumentTableWithDescriptor:table_descriptor(
                                           MTL_VERTEX_UNIFORM_INDEX + 1, 0, 0)
                                 error:&error];
    lane->ftable = [device
        newArgumentTableWithDescriptor:table_descriptor(
                                           MTL_FRAGMENT_UNIFORM_INDEX + 1,
                                           MTL_FIRST_TEXTURE_INDEX +
                                               MTL_NUM_TEXTURE_SLOTS,
                                           MTL_FIRST_TEXTURE_INDEX +
                                               MTL_NUM_TEXTURE_SLOTS)
                                 error:&error];
    lane->ctable = [device newArgumentTableWithDescriptor:table_descriptor(3, 0,
                                                                           0)
                                                    error:&error];
    return lane->queue && lane->event && lane->vtable && lane->ftable &&
           lane->ctable;
}

static void count_gpu_time(MtlBackend *owner, double start, double end,
                           NSError *error, unsigned int weight);

static void lane_destroy(Lane *lane)
{
    for (int i = 0; i < LANE_BUFFERS; i++) {
        [lane->buffers[i] release];
        [lane->allocators[i] release];
    }
    [lane->vtable release];
    [lane->ftable release];
    [lane->ctable release];
    [lane->event release];
    [lane->queue release];
}

static void lane_wait(Lane *lane, uint64_t value)
{
    if (lane->event.signaledValue < value) {
        uint64_t start = now_ns();

        [lane->event waitUntilSignaledValue:value timeoutMS:UINT64_MAX];
        if (g_backend) {
            STAT_ADD(g_backend, lane_wait_ns, now_ns() - start);
            STAT_ADD(g_backend, lane_waits, 1);
        }
    }
}

/* The command buffer being filled, created on demand. */
static id<MTL4CommandBuffer> lane_open(Lane *lane)
{
    if (lane->open) {
        return lane->open;
    }

    unsigned int i = lane->next;
    lane->next = (i + 1) % LANE_BUFFERS;
    /* The allocator is free when the GPU finished what it recorded last */
    lane_wait(lane, lane->done_at[i]);
    [lane->allocators[i] reset];
    [lane->buffers[i] beginCommandBufferWithAllocator:lane->allocators[i]];
    lane->open_index = i;
    lane->open = lane->buffers[i];
    __atomic_store_n(&lane->recording, true, __ATOMIC_RELEASE);
    return lane->open;
}

/* Start timing a late present; returns its id for note_screen_time */
static uint64_t begin_screen_time(MtlBackend *backend, double flip,
                                  bool repeat)
{
    pthread_mutex_lock(&backend->shown_lock);
    uint64_t seq = ++backend->screen_seq;
    unsigned int i = seq % SCREEN_TIMES;
    backend->screen_times[i].seq = seq;
    backend->screen_times[i].flip = flip;
    backend->screen_times[i].gpu_end = 0.0;
    backend->screen_times[i].handed_over = 0.0;
    backend->screen_times[i].shown = 0.0;
    backend->screen_times[i].repeat = repeat;
    pthread_mutex_unlock(&backend->shown_lock);
    return seq;
}

/* Late present seq is given to iOS now, by the CPU and not with its commands */
static void note_handed_over(MtlBackend *backend, uint64_t seq)
{
    unsigned int i = seq % SCREEN_TIMES;

    pthread_mutex_lock(&backend->shown_lock);
    if (backend->screen_times[i].seq == seq) {
        backend->screen_times[i].handed_over = CACurrentMediaTime();
    }
    pthread_mutex_unlock(&backend->shown_lock);
}

/*
 * One of the two times of late present seq (the other 0); counts the delay
 * when both are known. A dropped frame never gets an on-screen time.
 */
static void note_screen_time(MtlBackend *backend, uint64_t seq, double gpu_end,
                             double shown)
{
    unsigned int i = seq % SCREEN_TIMES;
    double delay = 0.0, flip = 0.0, ready = 0.0;
    bool repeat = false;

    pthread_mutex_lock(&backend->shown_lock);
    if (backend->screen_times[i].seq == seq) {
        if (gpu_end > 0.0) {
            backend->screen_times[i].gpu_end = gpu_end;
        }
        if (shown > 0.0) {
            backend->screen_times[i].shown = shown;
        }
        if (backend->screen_times[i].gpu_end > 0.0 &&
            backend->screen_times[i].shown > 0.0) {
            delay = backend->screen_times[i].shown -
                    backend->screen_times[i].gpu_end;
            shown = backend->screen_times[i].shown;
            ready = MAX(backend->screen_times[i].gpu_end,
                        backend->screen_times[i].handed_over);
            flip = backend->screen_times[i].flip;
            repeat = backend->screen_times[i].repeat;
            backend->screen_times[i].seq = 0;
        }
    }
    pthread_mutex_unlock(&backend->shown_lock);

    if (delay > 0.0) {
        uint64_t ns = (uint64_t)(delay * 1e9);
        xemu_ios_frame_lock_shown(flip, ready, shown, repeat);
        STAT_ADD(backend, to_screen_ns, ns);
        STAT_ADD(backend, to_screen_count, 1);
        stat_max(&backend->stats.to_screen_max, ns);
    }
}

/*
 * One present command buffer, for the present pass line. committed is the
 * host time (CACurrentMediaTime) just before the commit; copy_done says
 * whether the frame's copy had already finished on the GPU by then, so a
 * delay there is not the wait for the frame.
 */
static void count_present_time(MtlBackend *owner, double committed,
                               double start, double end, bool copy_done)
{
    if (start > committed) {
        uint64_t delay = (uint64_t)((start - committed) * 1e9);
        STAT_ADD(owner, present_queue_ns, delay);
        stat_max(&owner->stats.present_queue_max, delay);
        if (copy_done) {
            STAT_ADD(owner, present_done_ns, delay);
            stat_max(&owner->stats.present_done_max, delay);
        } else {
            stat_max(&owner->stats.present_pending_max, delay);
        }
    }
    if (end > start) {
        STAT_ADD(owner, present_gpu_ns, (uint64_t)((end - start) * 1e9));
    }
    STAT_ADD(owner, present_cbs, 1);
    if (copy_done) {
        STAT_ADD(owner, present_done_cbs, 1);
    }
}

/* Whether the GPU has finished the main lane's work up to value */
static bool main_done(MtlBackend *backend, uint64_t value)
{
    return backend->main.event.signaledValue >= value;
}

/*
 * Submit the open command buffer. With a drawable, the queue waits for it
 * before the work and signals it after, and it is then ready to present.
 * A late present passes its begin_screen_time id (0: none); its GPU timing
 * then goes to the present pass line, with copy_done as for
 * count_present_time.
 */
static void lane_commit_timed(MtlBackend *backend, Lane *lane,
                              id<CAMetalDrawable> drawable,
                              uint64_t screen_seq, bool copy_done)
{
    id<MTL4CommandBuffer> buffers[1] = { lane->open };

    uint64_t commit_start = now_ns();

    [lane->open endCommandBuffer];
    if (drawable) {
        [lane->queue waitForDrawable:drawable];
    }
    /*
     * Feedback (GPU time, errors) comes once per options object: the first
     * build shared one and got a single callback for the whole run
     * (log 6d038bd7: feedback=1, then 0 per 5 s).
     */
    unsigned int weight = lane == &backend->main ? backend->feedback_weight : 1;
    if (!weight) {
        [lane->queue commit:buffers count:1];
    } else {
        MTL4CommitOptions *options = [[MTL4CommitOptions alloc] init];
        MtlBackend *owner = backend;
        double committed = screen_seq ? CACurrentMediaTime() : 0.0;
        handler_enter(backend);
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            count_gpu_time(owner, feedback.GPUStartTime, feedback.GPUEndTime,
                           feedback.error, weight);
            if (screen_seq) {
                count_present_time(owner, committed, feedback.GPUStartTime,
                                   feedback.GPUEndTime, copy_done);
                note_screen_time(owner, screen_seq, feedback.GPUEndTime, 0.0);
            }
            handler_leave(owner);
        }];
        [lane->queue commit:buffers count:1 options:options];
        [options release];
    }
    if (drawable) {
        [lane->queue signalDrawable:drawable];
    }
    uint64_t value = lane->submitted + 1;
    [lane->queue signalEvent:lane->event value:value];
    lane->done_at[lane->open_index] = value;
    STAT_ADD(backend, commit_ns, now_ns() - commit_start);
    STAT_ADD(backend, commits, 1);
    lane->open = nil;
    /* In this order: see lane_tag */
    __atomic_store_n(&lane->submitted, value, __ATOMIC_RELEASE);
    __atomic_store_n(&lane->recording, false, __ATOMIC_RELEASE);
}

static void lane_commit(MtlBackend *backend, Lane *lane,
                        id<CAMetalDrawable> drawable)
{
    lane_commit_timed(backend, lane, drawable, 0, false);
}

/*
 * Order this encoder after the earlier work of its queue that it depends on.
 * The GPU only writes memory from fragment work (attachments, visibility
 * results), blits and dispatches; vertex shaders only read what the CPU wrote
 * (the ring and constants). So a render pass's fragment work, and a compute
 * encoder's blits and dispatches, wait for earlier fragment, blit and
 * dispatch work, and vertex work may start early, as it did with Metal's
 * own hazard tracking. A full barrier on every encoder drained the GPU many
 * times a frame (log 70d6d1ba: GPU 15-24 ms per frame vs ~10-20 ms classic).
 * XEMU_IOS_METAL4_FULL_BARRIERS=1 restores the full barrier.
 */
static void barrier_before(id<MTL4CommandEncoder> encoder, bool render)
{
    static int full = -1;
    if (full < 0) {
        const char *env = getenv("XEMU_IOS_METAL4_FULL_BARRIERS");
        full = env && !strcmp(env, "1");
        fprintf(stderr, "xemu_ios: metal4: %s barriers between passes\n",
                full ? "full" : "stage");
    }

    MTLStages writers = MTLStageFragment | MTLStageTile | MTLStageBlit |
                        MTLStageDispatch;
    MTLStages mine = render ? MTLStageFragment | MTLStageTile :
                              MTLStageBlit | MTLStageDispatch;
    [encoder barrierAfterQueueStages:full ? MTLStageAll : writers
                         beforeStages:full ? MTLStageAll : mine
                    visibilityOptions:MTL4VisibilityOptionDevice];
}

static MTL4RenderPassDescriptor *new_pass(void)
{
    return [[[MTL4RenderPassDescriptor alloc] init] autorelease];
}

static id<MTL4RenderCommandEncoder> lane_render(Lane *lane,
                                                MTL4RenderPassDescriptor *desc)
{
    id<MTL4RenderCommandEncoder> encoder =
        [lane_open(lane) renderCommandEncoderWithDescriptor:desc];

    if (encoder) {
        barrier_before(encoder, true);
        [encoder setArgumentTable:lane->vtable atStages:MTLRenderStageVertex];
        [encoder setArgumentTable:lane->ftable atStages:MTLRenderStageFragment];
    }
    return encoder;
}

static id<MTL4ComputeCommandEncoder> lane_compute(Lane *lane)
{
    id<MTL4ComputeCommandEncoder> encoder =
        [lane_open(lane) computeCommandEncoder];

    if (encoder) {
        barrier_before(encoder, false);
    }
    return encoder;
}

static void wait_for(MtlBackend *backend, uint64_t value)
{
    lane_wait(&backend->main, value);
}

static void queries_finished(MtlBackend *backend, uint64_t upto)
{
    uint64_t done = __atomic_load_n(&backend->queries_done, __ATOMIC_RELAXED);

    while (done < upto &&
           !__atomic_compare_exchange_n(&backend->queries_done, &done, upto,
                                        true, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
    }
}

static void end_pass(MtlBackend *backend)
{
    if (!backend->pass) {
        return;
    }

    [backend->pass endEncoding];
    [backend->pass release];
    [backend->pass_color release];
    [backend->pass_depth release];
    backend->pass = nil;
    backend->pass_color = nil;
    backend->pass_depth = nil;
    backend->pass_pipeline = nil;
    backend->pass_query = -1;
}

static id<MTL4CommandBuffer> open_commands(MtlBackend *backend)
{
    return lane_open(&backend->main);
}

/* An encoder of the main lane, after ending the open draw pass */
static id<MTL4RenderCommandEncoder> begin_render(MtlBackend *backend,
                                                 MTL4RenderPassDescriptor *desc)
{
    end_pass(backend);
    return lane_render(&backend->main, desc);
}

static id<MTL4ComputeCommandEncoder> begin_compute(MtlBackend *backend)
{
    end_pass(backend);
    return lane_compute(&backend->main);
}

/*
 * Room for constants in the main lane's arena. May wait for the GPU, which
 * ends the open pass: call it before starting the encoder that uses them.
 */
static ConstArena *consts_reserve(MtlBackend *backend, size_t need)
{
    if (backend->consts.offset + need + RING_ALIGN > backend->consts.size) {
        mtl_backend_wait(backend);
    }
    return &backend->consts;
}

static bool main_const(MtlBackend *backend, const void *data, size_t size,
                       MTLGPUAddress *address)
{
    return arena_alloc(consts_reserve(backend, size), data, size, address);
}

/* @weight: how many frames this one stands for */
static void count_gpu_time(MtlBackend *owner, double start, double end,
                           NSError *error, unsigned int weight)
{
    STAT_ADD(owner, feedback_calls, 1);
    if (end <= 0.0) {
        STAT_ADD(owner, feedback_zero, 1);
    }
    if (error) {
        STAT_ADD(owner, errors, 1);
        if (__atomic_fetch_add(&owner->command_errors, 1, __ATOMIC_RELAXED) <
            8) {
            fprintf(stderr,
                    "xemu_ios: metal4: command buffer failed: %s (%s %ld)\n",
                    error.localizedDescription.UTF8String,
                    error.domain.UTF8String, (long)error.code);
        }
    }
    pthread_mutex_lock(&owner->gpu_lock);
    start = MAX(start, owner->gpu_last_end);
    owner->gpu_last_end = MAX(owner->gpu_last_end, end);
    pthread_mutex_unlock(&owner->gpu_lock);
    if (end > start) {
        __atomic_fetch_add(&owner->gpu_ns,
                           (uint64_t)((end - start) * 1e9) * weight,
                           __ATOMIC_RELAXED);
    }
}

static const char *present_path_name(MtlBackend *backend)
{
    return backend->present_legacy    ? "plain" :
           backend->present_when_done ? "metal4-done" :
                                        "metal4";
}

/* One line every 5 s on where this backend's CPU time and waiting went */
static void report_stats(MtlBackend *backend)
{
    uint64_t now = now_ns();
    double seconds = now / 1e9;

    if (backend->stats.last_report == 0.0) {
        backend->stats.last_report = seconds;
        return;
    }
    if (seconds - backend->stats.last_report < 5.0) {
        return;
    }

    double elapsed = seconds - backend->stats.last_report;
    backend->stats.last_report = seconds;
#define TAKE(field) __atomic_exchange_n(&backend->stats.field, 0, \
                                        __ATOMIC_RELAXED)
    uint64_t lane_wait = TAKE(lane_wait_ns), lane_waits = TAKE(lane_waits);
    uint64_t full_wait = TAKE(full_wait_ns), full_waits = TAKE(full_waits);
    uint64_t frame_wait = TAKE(frame_wait_ns), frames = TAKE(frames);
    uint64_t res = TAKE(res_ns), res_commits = TAKE(res_commits);
    uint64_t commit = TAKE(commit_ns), commits = TAKE(commits);
    uint64_t fb = TAKE(feedback_calls), fb_zero = TAKE(feedback_zero);
    uint64_t errors = TAKE(errors);
    uint64_t late_runs = TAKE(late_runs), late_start = TAKE(late_start_ns);
    uint64_t late_start_max = TAKE(late_start_max);
    uint64_t late_drawable = TAKE(late_drawable_ns);
    uint64_t late_drawable_max = TAKE(late_drawable_max);
    uint64_t late_full = TAKE(late_full);
    uint64_t gates_forced = TAKE(gates_forced);
    /* The parts before the totals: they are added after them */
    uint64_t done_cbs = TAKE(present_done_cbs);
    uint64_t done_queue = TAKE(present_done_ns);
    uint64_t done_max = TAKE(present_done_max);
    uint64_t pending_max = TAKE(present_pending_max);
    uint64_t present_cbs = TAKE(present_cbs);
    uint64_t present_queue = TAKE(present_queue_ns);
    uint64_t present_queue_max = TAKE(present_queue_max);
    uint64_t present_gpu = TAKE(present_gpu_ns);
    uint64_t to_screen_count = TAKE(to_screen_count);
    uint64_t to_screen = TAKE(to_screen_ns);
    uint64_t to_screen_max = TAKE(to_screen_max);
#undef TAKE
    fprintf(stderr,
            "xemu_ios: metal4: per %.1fs: waits(any)=%.0fms/%llu "
            "(full=%.0fms/%llu frame=%.0fms/%llu) commits=%llu/%.0fms "
            "residency_commits=%llu/%.0fms feedback=%llu zero_time=%llu "
            "gpu_errors=%llu dead_pending=%u\n",
            elapsed, lane_wait / 1e6, (unsigned long long)lane_waits,
            full_wait / 1e6, (unsigned long long)full_waits,
            frame_wait / 1e6, (unsigned long long)frames,
            (unsigned long long)commits, commit / 1e6,
            (unsigned long long)res_commits, res / 1e6,
            (unsigned long long)fb, (unsigned long long)fb_zero,
            (unsigned long long)errors, backend->dead_count);
    fprintf(stderr,
            "xemu_ios: metal4: late presents: shown=%llu request_to_commit "
            "avg=%.1fms max=%.1fms drawable_wait avg=%.1fms max=%.1fms "
            "no_free_copy=%llu forced_gates=%llu\n",
            (unsigned long long)late_runs,
            late_runs ? late_start / 1e6 / late_runs : 0.0,
            late_start_max / 1e6,
            late_runs ? late_drawable / 1e6 / late_runs : 0.0,
            late_drawable_max / 1e6, (unsigned long long)late_full,
            (unsigned long long)gates_forced);
    if (present_cbs) {
        /* Relaxed counters: keep a part from passing its total */
        done_cbs = MIN(done_cbs, present_cbs);
        done_queue = MIN(done_queue, present_queue);
        uint64_t pending_cbs = present_cbs - done_cbs;
        fprintf(stderr,
                "xemu_ios: metal4: present pass (%s queue): commit_to_gpu "
                "avg=%.1fms max=%.1fms gpu_span avg=%.1fms | copy done at "
                "commit: n=%llu avg=%.1fms max=%.1fms | copy pending: n=%llu "
                "avg=%.1fms max=%.1fms\n",
                present_path_name(backend),
                present_queue / 1e6 / present_cbs, present_queue_max / 1e6,
                present_gpu / 1e6 / present_cbs, (unsigned long long)done_cbs,
                done_cbs ? done_queue / 1e6 / done_cbs : 0.0, done_max / 1e6,
                (unsigned long long)pending_cbs,
                pending_cbs ? (present_queue - done_queue) / 1e6 / pending_cbs :
                              0.0,
                pending_max / 1e6);
    }
    if (to_screen_count) {
        fprintf(stderr,
                "xemu_ios: metal4: gpu_end_to_screen (%s queue): n=%llu "
                "avg=%.1fms max=%.1fms\n",
                present_path_name(backend), (unsigned long long)to_screen_count,
                to_screen / 1e6 / to_screen_count, to_screen_max / 1e6);
    }
}

void mtl_backend_flush(MtlBackend *backend)
{
    @autoreleasepool {
        end_pass(backend);
        Lane *lane = &backend->main;

        if (lane->open) {
            res_sync(backend);
            id<CAMetalDrawable> drawable = backend->pending_drawable;
            backend->pending_drawable = nil;
            bool queries = backend->queries_taken != backend->queries_submitted;
            uint64_t upto = backend->queries_taken;

            lane_commit(backend, lane, drawable);
            if (drawable) {
                [drawable present];
                [drawable release];
            }
            if (queries) {
                void (*done)(void *) = backend->query_done;
                void *opaque = backend->query_opaque;
                MtlBackend *owner = backend;

                backend->queries_submitted = upto;
                handler_enter(backend);
                [lane->event notifyListener:backend->listener
                                    atValue:lane->submitted
                                      block:^(id<MTLSharedEvent> event,
                                              uint64_t value) {
                    queries_finished(owner, upto);
                    if (done) {
                        /*
                         * Not from here: done takes a lock whose holder may
                         * be waiting for the GPU and its handlers.
                         */
                        dispatch_async(dispatch_get_global_queue(
                                           QOS_CLASS_USER_INTERACTIVE, 0),
                                       ^{ done(opaque); });
                    }
                    handler_leave(owner);
                }];
            }
            backend->draws_since_submit = 0;
            backend->submits++;
        }
        reap(backend);
        report_stats(backend);
    }
}

void mtl_backend_wait(MtlBackend *backend)
{
    @autoreleasepool {
        uint64_t start = now_ns();

        mtl_backend_flush(backend);
        /* Commits of one queue finish in order, so the last covers all */
        wait_for(backend, backend->main.submitted);
        STAT_ADD(backend, full_wait_ns, now_ns() - start);
        STAT_ADD(backend, full_waits, 1);
        queries_finished(backend, backend->queries_submitted);
        backend->frame_value = 0;
        backend->ring_offset = 0;
        backend->consts.offset = 0;
        reap(backend);
    }
}

bool mtl_backend_enable_frame_ahead(MtlBackend *backend)
{
    backend->spare_ring =
        [backend->device newBufferWithLength:RING_SIZE
                                     options:MTLResourceStorageModeShared];
    res_add(backend, backend->spare_ring);
    backend->frame_ahead = backend->spare_ring != nil;
    return backend->frame_ahead;
}

void mtl_backend_end_frame(MtlBackend *backend)
{
    @autoreleasepool {
        mtl_backend_flush(backend);
        if (backend->frame_value) {
            uint64_t start = now_ns();

            wait_for(backend, backend->frame_value);
            STAT_ADD(backend, frame_wait_ns, now_ns() - start);
            queries_finished(backend, backend->frame_queries);
        }
        STAT_ADD(backend, frames, 1);
        if (__atomic_load_n(&backend->command_errors, __ATOMIC_RELAXED)) {
            backend->feedback_weight = 1;
        } else {
            backend->feedback_weight =
                ++backend->feedback_frame % FEEDBACK_EVERY ? 0 : FEEDBACK_EVERY;
        }
        backend->frame_value = backend->main.submitted;
        backend->frame_queries = backend->queries_submitted;

        /* The other ring was last used by the frame that just finished */
        id<MTLBuffer> ring = backend->ring;
        backend->ring = backend->spare_ring;
        backend->spare_ring = ring;
        backend->ring_offset = 0;
        backend->ring_gpu = backend->ring.gpuAddress;
        backend->consts = (ConstArena){
            (uint8_t *)backend->ring.contents + RING_DRAW_SIZE,
            backend->ring_gpu + RING_DRAW_SIZE, CONST_SIZE, 0,
        };
        reap(backend);
    }
}

static bool create_dummy_textures(MtlBackend *backend)
{
    static const struct {
        MTLTextureType type;
        MTLPixelFormat format;
    } kinds[] = {
        [MTL_SAMPLER_2D] = { MTLTextureType2D, MTLPixelFormatRGBA8Unorm },
        [MTL_SAMPLER_2D_UINT] = { MTLTextureType2D, MTLPixelFormatR32Uint },
        [MTL_SAMPLER_3D] = { MTLTextureType3D, MTLPixelFormatRGBA8Unorm },
        [MTL_SAMPLER_CUBE] = { MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm },
    };
    /* Mid grey, so that lighting and vertex colors stay visible */
    const uint32_t grey = 0xFF808080;

    for (int i = MTL_SAMPLER_2D; i <= MTL_SAMPLER_CUBE; i++) {
        MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
        desc.textureType = kinds[i].type;
        desc.pixelFormat = kinds[i].format;
        desc.width = 1;
        desc.height = 1;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        backend->dummy_textures[i] =
            [backend->device newTextureWithDescriptor:desc];
        [desc release];
        if (!backend->dummy_textures[i]) {
            return false;
        }
        res_add(backend, backend->dummy_textures[i]);

        int slices = kinds[i].type == MTLTextureTypeCube ? 6 : 1;
        for (int slice = 0; slice < slices; slice++) {
            [backend->dummy_textures[i]
                replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
                  mipmapLevel:0
                        slice:slice
                    withBytes:&grey
                  bytesPerRow:sizeof(grey)
                bytesPerImage:kinds[i].type == MTLTextureType3D ?
                                  sizeof(grey) : 0];
        }
    }

    /* Samplers bound through argument tables must allow argument buffers */
    MTLSamplerDescriptor *sampler = [[MTLSamplerDescriptor alloc] init];
    sampler.supportArgumentBuffers = YES;
    backend->dummy_sampler =
        [backend->device newSamplerStateWithDescriptor:sampler];
    [sampler release];
    return backend->dummy_sampler != nil;
}

static id<MTLComputePipelineState> new_compute_pipeline(MtlBackend *backend,
                                                        NSString *name)
{
    id<MTLFunction> function = [backend->library newFunctionWithName:name];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline =
        [backend->device newComputePipelineStateWithFunction:function
                                                       error:&error];
    [function release];
    if (!pipeline) {
        fprintf(stderr, "xemu_ios: metal: %s failed: %s\n", name.UTF8String,
                error.localizedDescription.UTF8String);
    }
    return pipeline;
}

static bool create_swizzle(MtlBackend *backend)
{
    backend->swizzle_pipeline = new_compute_pipeline(backend, @"swizzle_cs");
    backend->unswizzle_pipeline =
        new_compute_pipeline(backend, @"unswizzle_cs");
    return backend->swizzle_pipeline && backend->unswizzle_pipeline;
}

static bool create_depth_fill(MtlBackend *backend)
{
    id<MTLFunction> vs =
        [backend->library newFunctionWithName:@"depth_fill_vs"];
    MTLRenderPipelineDescriptor *desc =
        [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vs;
    desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    desc.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;

    NSError *error = nil;
    backend->depth_fill_pipeline =
        [backend->device newRenderPipelineStateWithDescriptor:desc
                                                        error:&error];
    [desc release];
    [vs release];
    if (!backend->depth_fill_pipeline) {
        fprintf(stderr, "xemu_ios: metal: depth fill pipeline failed: %s\n",
                error.localizedDescription.UTF8String);
        return false;
    }

    /* Indexed by which of depth (1) and stencil (2) are written */
    for (int i = 1; i < 4; i++) {
        MTLDepthStencilDescriptor *state =
            [[MTLDepthStencilDescriptor alloc] init];
        state.depthCompareFunction = MTLCompareFunctionAlways;
        state.depthWriteEnabled = (i & 1) != 0;
        if (i & 2) {
            MTLStencilDescriptor *stencil = [[MTLStencilDescriptor alloc] init];
            stencil.stencilCompareFunction = MTLCompareFunctionAlways;
            stencil.depthStencilPassOperation = MTLStencilOperationReplace;
            state.frontFaceStencil = stencil;
            state.backFaceStencil = stencil;
            [stencil release];
        }
        backend->depth_fill_states[i] =
            [backend->device newDepthStencilStateWithDescriptor:state];
        [state release];
    }
    return true;
}

/*
 * Make a layer's drawables resident on both queues, as the newest layer. The
 * oldest one leaves when there are too many: nothing is drawn there anymore.
 */
static void add_layer_set(MtlBackend *backend, CAMetalLayer *layer)
{
    if (@available(iOS 26.0, macOS 26.0, *)) {
        id<MTLResidencySet> set = layer.residencySet;
        unsigned int n = backend->num_layer_sets, at = 0;

        if (!set) {
            return;
        }
        while (at < n && backend->layer_sets[at] != set) {
            at++;
        }
        bool known = at < n;
        if (known || n == MAX_LAYER_SETS) {
            at = known ? at : 0;
            id<MTLResidencySet> old = backend->layer_sets[at];
            memmove(&backend->layer_sets[at], &backend->layer_sets[at + 1],
                    (n - at - 1) * sizeof(backend->layer_sets[0]));
            n--;
            if (known) {
                /* Back to an earlier layer: only its place changes */
                backend->layer_sets[n] = old;
                return;
            }
            [backend->main.queue removeResidencySet:old];
            [backend->present.queue removeResidencySet:old];
            [old release];
        }
        [backend->main.queue addResidencySet:set];
        [backend->present.queue addResidencySet:set];
        backend->layer_sets[n] = [set retain];
        backend->num_layer_sets = n + 1;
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
        pthread_mutex_init(&backend->gpu_lock, NULL);
        pthread_mutex_init(&backend->drawable_lock, NULL);
        pthread_mutex_init(&backend->shown_lock, NULL);
        pthread_mutex_init(&backend->skin_lock, NULL);
        pthread_mutex_init(&backend->res_lock, NULL);
        pthread_mutex_init(&backend->dead_lock, NULL);
        pthread_mutex_init(&backend->late_lock, NULL);
        pthread_mutex_init(&backend->gate_lock, NULL);
        backend->late_latest.slot = -1; /* No frame held yet */
        backend->feedback_weight = 1; /* If frames are not ended, on all */
        backend->drawable_queue = dispatch_queue_create(
            "xemu.metal.drawables",
            dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        backend->event_queue = dispatch_queue_create(
            "xemu.metal4.events",
            dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        backend->layer = [layer retain];
        /* Only ever rendered to: lets the drawable stay compressed */
        layer.framebufferOnly = YES;
        backend->device = MTLCreateSystemDefaultDevice();
        if (!backend->device ||
            ![backend->device supportsFamily:MTLGPUFamilyMetal4]) {
            *error = "Metal renderer: this GPU does not support Metal 4";
            mtl_backend_destroy(backend);
            return NULL;
        }
        g_backend = backend;

        MTLResidencySetDescriptor *set_desc =
            [[[MTLResidencySetDescriptor alloc] init] autorelease];
        set_desc.initialCapacity = 1024;
        NSError *set_error = nil;
        backend->resident = [backend->device newResidencySetWithDescriptor:set_desc
                                                                      error:&set_error];
        backend->listener = [[MTLSharedEventListener alloc]
            initWithDispatchQueue:backend->event_queue];
        if (!backend->resident || !backend->listener ||
            !lane_create(backend, &backend->main) ||
            !lane_create(backend, &backend->present)) {
            *error = "Metal renderer: could not set up Metal 4 queues";
            mtl_backend_destroy(backend);
            return NULL;
        }
        [backend->main.queue addResidencySet:backend->resident];
        [backend->present.queue addResidencySet:backend->resident];
        const char *present_queue = getenv("XEMU_IOS_METAL4_PRESENT_QUEUE");
        backend->legacy_present = [backend->device newCommandQueue];
        backend->legacy_event = [backend->device newSharedEvent];
        backend->gate_event = [backend->device newSharedEvent];
        backend->present_when_done =
            present_queue && !strcmp(present_queue, "metal4-done");
        backend->present_legacy = backend->legacy_present &&
                                  backend->legacy_event &&
                                  !backend->present_when_done &&
                                  !(present_queue &&
                                    !strcmp(present_queue, "metal4"));
        fprintf(stderr, "xemu_ios: metal4: presents on the %s queue%s\n",
                backend->present_legacy ? "plain Metal" : "Metal 4",
                backend->present_when_done ? ", once the GPU is done" : "");

        backend->submit_draws = 256;
        backend->vram = [backend->device
            newBufferWithBytesNoCopy:vram
                              length:vram_size
                             options:MTLResourceStorageModeShared
                         deallocator:nil];
        if (!backend->vram) {
            *error = "Metal renderer: could not set up video memory access";
            mtl_backend_destroy(backend);
            return NULL;
        }
        res_add(backend, backend->vram);

        NSError *compile_error = nil;
        backend->library = [backend->device newLibraryWithSource:shader_source
                                                         options:nil
                                                           error:&compile_error];
        if (backend->library) {
            backend->display_pipeline = new_pipeline(
                backend, @"display_fs", MTLPixelFormatBGRA8Unorm,
                MTLColorWriteMaskAll);
            backend->skin_pipeline = new_skin_pipeline(backend);
            /* Without it, presents just leave the video out */
            backend->overlay_pipeline = new_pipeline(
                backend, @"display_overlay_fs", MTLPixelFormatBGRA8Unorm,
                MTLColorWriteMaskAll);
        } else {
            fprintf(stderr, "xemu_ios: metal4: shader compile failed: %s\n",
                    compile_error.localizedDescription.UTF8String);
        }
        if (!backend->display_pipeline ||
            !fill_pipeline(backend, MTL_IMAGE_BGRA8, MTL_CHANNEL_ALL)) {
            *error = "Metal renderer: could not build shaders";
            mtl_backend_destroy(backend);
            return NULL;
        }

        backend->ring = [backend->device
            newBufferWithLength:RING_SIZE
                        options:MTLResourceStorageModeShared];
        backend->visibility = [backend->device
            newBufferWithLength:MTL_MAX_QUERIES * sizeof(uint64_t)
                        options:MTLResourceStorageModeShared];
        backend->present_consts = [backend->device
            newBufferWithLength:LANE_BUFFERS * PRESENT_CONST_SLICE
                        options:MTLResourceStorageModeShared];
        backend->pass_query = -1;
        if (!backend->ring || !backend->visibility ||
            !backend->present_consts || !create_dummy_textures(backend) ||
            !create_depth_fill(backend) || !create_swizzle(backend)) {
            *error = "Metal renderer: could not set up drawing resources";
            mtl_backend_destroy(backend);
            return NULL;
        }
        res_add(backend, backend->ring);
        res_add(backend, backend->visibility);
        res_add(backend, backend->present_consts);
        backend->ring_gpu = backend->ring.gpuAddress;
        backend->consts = (ConstArena){
            (uint8_t *)backend->ring.contents + RING_DRAW_SIZE,
            backend->ring_gpu + RING_DRAW_SIZE, CONST_SIZE, 0,
        };

        if (@available(iOS 16.4, macOS 11.0, *)) {
            backend->supports_bc = backend->device.supportsBCTextureCompression;
        }
        backend->supports_border_color =
            [backend->device supportsFamily:MTLGPUFamilyApple7];

        layer.device = backend->device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        if (!mtl_backend_set_layer(backend, layer)) {
            /* Same layer as the one given above: just its residency set */
            add_layer_set(backend, layer);
        }
        res_sync(backend);

        fprintf(stderr,
                "xemu_ios: metal: Metal 4 backend, device %s, %zu MiB video "
                "memory, bc_textures=%d border_color=%d\n",
                backend->device.name.UTF8String, vram_size >> 20,
                backend->supports_bc, backend->supports_border_color);
        return backend;
    }
}

bool mtl4_backend_supported(void)
{
    bool supported = false;

    if (@available(iOS 26.0, macOS 26.0, *)) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        supported = device && [device supportsFamily:MTLGPUFamilyMetal4];
        [device release];
    }
    return supported;
}

void mtl_backend_destroy(MtlBackend *backend)
{
    if (!backend) {
        return;
    }

    if (backend->main.queue) {
        mtl_backend_wait(backend);
    }
    if (backend->drawable_queue) {
        /* Let a present in progress finish before the layer goes */
        dispatch_sync(backend->drawable_queue, ^{});
    }
    if (backend->present.queue) {
        lane_wait(&backend->present, backend->present.submitted);
    }
    if (backend->legacy_present) {
        /* Commands of one queue finish in order */
        id<MTLCommandBuffer> last = [backend->legacy_present commandBuffer];
        [last commit];
        [last waitUntilCompleted];
    }
    if (backend->event_queue) {
        dispatch_sync(backend->event_queue, ^{});
    }
    /*
     * The GPU is done, but its handlers may still be on their way, and iOS may
     * never call a presented handler while the app goes away: do not wait long,
     * and then leave what they use allocated.
     */
    bool handlers_done = false;
    for (int ms = 0; ms < 250 && !handlers_done; ms++) {
        handlers_done =
            __atomic_load_n(&backend->handlers, __ATOMIC_ACQUIRE) <= 0;
        if (!handlers_done) {
            usleep(1000);
        }
    }
    if (backend->main.queue) {
        reap(backend);
    }
    if (backend->drawable_queue) {
        dispatch_release(backend->drawable_queue);
    }
    if (backend->event_queue) {
        dispatch_release(backend->event_queue);
    }
    for (int i = 0; i < MTL_IMAGE_FORMAT_COUNT; i++) {
        for (int j = 0; j < CHANNEL_MASKS; j++) {
            [backend->fill_pipelines[i][j] release];
        }
    }
    [backend->display_pipeline release];
    [backend->fxaa_pipeline release];
    [backend->fxaa_texture release];
    [backend->overlay_pipeline release];
    [backend->depth_fill_pipeline release];
    [backend->depth_pack_pipeline release];
    [backend->depth_pack_u32_pipeline release];
    [backend->depth_pack_r16_pipeline release];
    for (int i = 0; i < MTL_IMAGE_YUY2; i++) {
        [backend->resample_pipelines[i] release];
        [backend->resample_textures[i] release];
    }
    [backend->flip_signs_pipeline release];
    [backend->visibility release];
    for (int i = 0; i < 4; i++) {
        [backend->depth_fill_states[i] release];
    }
    for (int i = 0; i <= MTL_SAMPLER_CUBE; i++) {
        [backend->dummy_textures[i] release];
    }
    for (int i = 0; i < LATE_SLOTS; i++) {
        [backend->late_textures[i] release];
    }
    [backend->late_latest.frame release];
    for (int i = 0; i < MTL_SKIN_MAX_QUADS; i++) {
        [backend->skin_textures[i] release];
    }
    [backend->skin_pipeline release];
    [backend->dummy_sampler release];
    [backend->ring release];
    [backend->spare_ring release];
    [backend->present_consts release];
    [backend->swizzle_scratch release];
    [backend->swizzle_pipeline release];
    [backend->unswizzle_pipeline release];
    [backend->library release];
    [backend->vram release];
    for (unsigned int i = 0; i < backend->num_layer_sets; i++) {
        [backend->layer_sets[i] release];
    }
    [backend->listener release];
    [backend->legacy_present release];
    [backend->legacy_event release];
    [backend->gate_event release];
    lane_destroy(&backend->main);
    lane_destroy(&backend->present);
    [backend->resident release];
    [backend->device release];
    [backend->layer release];
    if (g_backend == backend) {
        g_backend = NULL;
    }
    if (handlers_done) {
        free(backend->dead);
        free(backend);
    }
}

static MtlImage *new_image(MtlBackend *backend, MtlImageFormat format,
                           unsigned int width, unsigned int height,
                           unsigned int half_scale)
{
    if (width > MAX_TEXTURE_SIZE * 2 / half_scale ||
        height > MAX_TEXTURE_SIZE * 2 / half_scale) {
        return NULL;
    }

    @autoreleasepool {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:pixel_format(format)
                                         width:scaled(width, half_scale)
                                        height:scaled(height, half_scale)
                                     mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        if (format == MTL_IMAGE_YUY2) {
            desc.usage = MTLTextureUsageShaderRead; /* not renderable */
        }
        if (format == MTL_IMAGE_DEPTH_STENCIL) {
            desc.usage |= MTLTextureUsagePixelFormatView;
        }

        id<MTLTexture> texture =
            [backend->device newTextureWithDescriptor:desc];
        if (!texture) {
            return NULL;
        }
        res_add(backend, texture);

        MtlImage *image = calloc(1, sizeof(*image));
        image->texture = texture;
        image->format = format;
        image->width = width;
        image->height = height;
        image->half_scale = half_scale;

        if (format == MTL_IMAGE_DEPTH_STENCIL) {
            image->stencil = [texture
                newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];

            /* Define the contents; the guest may test before it clears */
            MTL4RenderPassDescriptor *pass = new_pass();
            pass.depthAttachment.texture = texture;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1.0;
            pass.stencilAttachment.texture = texture;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            [begin_render(backend, pass) endEncoding];
        }
        return image;
    }
}

void mtl_backend_set_scale(MtlBackend *backend, unsigned int half_scale)
{
    backend->half_scale = MAX(half_scale, 2);
}

MtlImage *mtl_image_create(MtlBackend *backend, MtlImageFormat format,
                           unsigned int width, unsigned int height)
{
    return new_image(backend, format, width, height, 2);
}

MtlImage *mtl_target_create(MtlBackend *backend, MtlImageFormat format,
                            unsigned int width, unsigned int height)
{
    return new_image(backend, format, width, height,
                     MAX(backend->half_scale, 2));
}

MtlImage *mtl_target_create_scaled(MtlBackend *backend, MtlImageFormat format,
                                   unsigned int width, unsigned int height,
                                   unsigned int half_scale)
{
    return new_image(backend, format, width, height, MAX(half_scale, 2));
}

unsigned int mtl_image_half_scale(const MtlImage *image)
{
    return image->half_scale;
}

MtlImageFormat mtl_image_format(const MtlImage *image)
{
    return image->format;
}

void mtl_image_destroy(MtlImage *image)
{
    if (!image) {
        return;
    }

    /* The GPU may still be using it: the texture is released once it is done */
    retire(g_backend, image->stencil, false);
    retire(g_backend, image->texture, true);
    free(image);
}

/*
 * A texture of the image's format at its guest size, for scaling through.
 * Encoders of the queue are ordered by barriers, so it can be reused at once.
 */
static id<MTLTexture> resample_texture(MtlBackend *backend,
                                       const MtlImage *image)
{
    id<MTLTexture> texture = backend->resample_textures[image->format];

    if (!texture || texture.width != image->width ||
        texture.height != image->height) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:pixel_format(image->format)
                                         width:image->width
                                        height:image->height
                                     mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        retire(backend, texture, true);
        texture = [backend->device newTextureWithDescriptor:desc];
        res_add(backend, texture);
        backend->resample_textures[image->format] = texture;
    }
    return texture;
}

/*
 * Copy between a scaled image and a texture at its guest size. Scaling up
 * takes the guest pixel under each texture pixel's centre; scaling down takes
 * the pixel at the middle (rounded down) of each guest pixel, which scaling up
 * gave that guest pixel's value.
 */
static bool resample(MtlBackend *backend, id<MTLTexture> dst,
                     id<MTLTexture> src, const MtlImage *image, bool up)
{
    MtlImageFormat format = image->format;

    if (!backend->resample_pipelines[format]) {
        backend->resample_pipelines[format] = new_pipeline(
            backend,
            format == MTL_IMAGE_R32_UINT ? @"resample_u32_fs" : @"resample_fs",
            pixel_format(format), MTLColorWriteMaskAll);
    }
    if (!backend->resample_pipelines[format] || !dst || !src) {
        return false;
    }

    unsigned int hs = image->half_scale;
    struct { uint32_t mul, add, div; } params = {
        up ? 2 : 2 * hs,
        up ? 1 : hs - 1,
        up ? hs : 4,
    };
    MTLGPUAddress params_at;
    if (!main_const(backend, &params, sizeof(params), &params_at)) {
        return false;
    }

    MTL4RenderPassDescriptor *pass = new_pass();
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTL4RenderCommandEncoder> encoder = begin_render(backend, pass);
    [backend->main.ftable setTexture:src.gpuResourceID atIndex:0];
    [backend->main.ftable setAddress:params_at atIndex:0];
    [encoder setRenderPipelineState:backend->resample_pipelines[format]];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                vertexStart:0
                vertexCount:3];
    [encoder endEncoding];
    return true;
}

/*
 * Copy a BGRA8 image with the signs of some components flipped, at its own
 * scale or down to guest size
 */
static bool flip_signs(MtlBackend *backend, id<MTLTexture> dst,
                       const MtlImage *src, bool down, unsigned int components)
{
    if (!backend->flip_signs_pipeline) {
        backend->flip_signs_pipeline = new_pipeline(
            backend, @"flip_signs_fs", MTLPixelFormatBGRA8Unorm,
            MTLColorWriteMaskAll);
    }
    if (!backend->flip_signs_pipeline || !dst || !src->texture ||
        src->format != MTL_IMAGE_BGRA8) {
        return false;
    }

    unsigned int hs = src->half_scale;
    struct { uint32_t mul, add, div, components; } params = {
        down ? 2 * hs : 1,
        down ? hs - 1 : 0,
        down ? 4 : 1,
        components,
    };
    MTLGPUAddress params_at;
    if (!main_const(backend, &params, sizeof(params), &params_at)) {
        return false;
    }

    MTL4RenderPassDescriptor *pass = new_pass();
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTL4RenderCommandEncoder> encoder = begin_render(backend, pass);
    [backend->main.ftable setTexture:src->texture.gpuResourceID atIndex:0];
    [backend->main.ftable setAddress:params_at atIndex:0];
    [encoder setRenderPipelineState:backend->flip_signs_pipeline];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                vertexStart:0
                vertexCount:3];
    [encoder endEncoding];
    return true;
}

/* Queue a copy of rows in a buffer into an image, scaling up if needed */
static void load_from_buffer(MtlBackend *backend, MtlImage *image,
                             id<MTLBuffer> buffer, size_t offset, size_t pitch)
{
    id<MTLTexture> to = image->half_scale == 2 ?
                            image->texture : resample_texture(backend, image);
    if (!to) {
        return;
    }

    id<MTL4ComputeCommandEncoder> blit = begin_compute(backend);
    [blit copyFromBuffer:buffer
               sourceOffset:offset
          sourceBytesPerRow:pitch
        sourceBytesPerImage:pitch * image->height
                 sourceSize:MTLSizeMake(image->width, image->height, 1)
                  toTexture:to
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    if (image->half_scale > 2) {
        resample(backend, image->texture, to, image, true);
    }
}

/* Queue a copy of an image into rows in a buffer, scaling down if needed */
static void store_to_buffer(MtlBackend *backend, MtlImage *image,
                            id<MTLBuffer> buffer, size_t offset, size_t pitch)
{
    id<MTLTexture> from = image->texture;

    if (image->half_scale > 2) {
        from = resample_texture(backend, image);
        if (!resample(backend, from, image->texture, image, false)) {
            return;
        }
    }

    id<MTL4ComputeCommandEncoder> blit = begin_compute(backend);
    [blit copyFromTexture:from
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(image->width, image->height, 1)
                 toBuffer:buffer
        destinationOffset:offset
   destinationBytesPerRow:pitch
 destinationBytesPerImage:pitch * image->height];
    [blit endEncoding];
}

void mtl_image_load(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                    size_t pitch)
{
    @autoreleasepool {
        load_from_buffer(backend, image, backend->vram, vram_offset, pitch);
    }
}

void mtl_image_store(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                     size_t pitch)
{
    @autoreleasepool {
        store_to_buffer(backend, image, backend->vram, vram_offset, pitch);
    }
}

/*
 * A replaced scratch buffer stays alive until the GPU is done with the work
 * that was queued while it was in use.
 */
static bool reserve_scratch(MtlBackend *backend, size_t size)
{
    if (backend->swizzle_scratch.length >= size) {
        return true;
    }

    retire(backend, backend->swizzle_scratch, true);
    backend->swizzle_scratch =
        [backend->device newBufferWithLength:size
                                     options:MTLResourceStorageModePrivate];
    res_add(backend, backend->swizzle_scratch);
    return backend->swizzle_scratch != nil;
}

/* Queue a compute pass that rearranges one image's pixels */
static void rearrange(MtlBackend *backend,
                      id<MTLComputePipelineState> pipeline,
                      const MtlImage *image, id<MTLBuffer> from,
                      id<MTLBuffer> to, size_t vram_offset, unsigned int bpp)
{
    struct { uint32_t offset, width, bpp, mask_x, mask_y; } params = {
        (uint32_t)vram_offset, image->width, bpp, 0, 0,
    };
    uint32_t out = 1;
    for (unsigned int bit = 1; bit < image->width || bit < image->height;
         bit <<= 1) {
        if (bit < image->width) {
            params.mask_x |= out;
            out <<= 1;
        }
        if (bit < image->height) {
            params.mask_y |= out;
            out <<= 1;
        }
    }

    MTLGPUAddress params_at;
    if (!main_const(backend, &params, sizeof(params), &params_at)) {
        return;
    }

    Lane *lane = &backend->main;
    id<MTL4ComputeCommandEncoder> encoder = begin_compute(backend);
    [encoder setComputePipelineState:pipeline];
    [lane->ctable setAddress:from.gpuAddress atIndex:0];
    [lane->ctable setAddress:to.gpuAddress atIndex:1];
    [lane->ctable setAddress:params_at atIndex:2];
    [encoder setArgumentTable:lane->ctable];
    NSUInteger wide = pipeline.threadExecutionWidth;
    NSUInteger high = pipeline.maxTotalThreadsPerThreadgroup / wide;
    [encoder dispatchThreads:MTLSizeMake(image->width, image->height, 1)
       threadsPerThreadgroup:MTLSizeMake(wide, MAX(high, 1), 1)];
    [encoder endEncoding];
}

void mtl_image_load_swizzled(MtlBackend *backend, MtlImage *image,
                             size_t vram_offset, unsigned int bpp)
{
    @autoreleasepool {
        size_t pitch = (size_t)image->width * bpp;

        if (!reserve_scratch(backend, pitch * image->height)) {
            return;
        }
        rearrange(backend, backend->unswizzle_pipeline, image, backend->vram,
                  backend->swizzle_scratch, vram_offset, bpp);
        load_from_buffer(backend, image, backend->swizzle_scratch, 0, pitch);
    }
}

void mtl_image_store_swizzled(MtlBackend *backend, MtlImage *image,
                              size_t vram_offset, unsigned int bpp)
{
    @autoreleasepool {
        size_t pitch = (size_t)image->width * bpp;

        if (!reserve_scratch(backend, pitch * image->height)) {
            return;
        }
        store_to_buffer(backend, image, backend->swizzle_scratch, 0, pitch);
        rearrange(backend, backend->swizzle_pipeline, image,
                  backend->swizzle_scratch, backend->vram, vram_offset, bpp);
    }
}

void mtl_image_clear(MtlBackend *backend, MtlImage *image, unsigned int x,
                     unsigned int y, unsigned int width, unsigned int height,
                     const float rgba[4], unsigned int channels)
{
    @autoreleasepool {
        bool whole = x == 0 && y == 0 && width == image->width &&
                     height == image->height && channels == MTL_CHANNEL_ALL;
        MTLGPUAddress color_at = 0;

        if (!whole) {
            main_const(backend, rgba, 4 * sizeof(float), &color_at);
        }

        MTL4RenderPassDescriptor *pass = new_pass();
        pass.colorAttachments[0].texture = image->texture;
        pass.colorAttachments[0].loadAction =
            whole ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);

        id<MTL4RenderCommandEncoder> encoder = begin_render(backend, pass);

        id<MTLRenderPipelineState> pipeline =
            whole ? nil : fill_pipeline(backend, image->format, channels);
        if (pipeline) {
            unsigned int s = image->half_scale;
            MTLScissorRect scissor = {
                scaled(x, s), scaled(y, s),
                scaled(x + width, s) - scaled(x, s),
                scaled(y + height, s) - scaled(y, s),
            };
            [encoder setRenderPipelineState:pipeline];
            [encoder setScissorRect:scissor];
            [backend->main.ftable setAddress:color_at atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }

        [encoder endEncoding];
    }
}

MtlShader *mtl_shader_create(MtlBackend *backend, const char *msl, char *error,
                             size_t error_size)
{
    @autoreleasepool {
        MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
        /*
         * Guest shaders depend on infinities and NaNs behaving. Relaxed math
         * (iOS 18+) keeps those but lets the compiler reassociate, fuse and
         * use faster arithmetic; Safe is fully IEEE (the old behavior).
         * XEMU_IOS_METAL_RELAXED_MATH=0 forces Safe.
         */
        static int relaxed = -1;
        if (relaxed < 0) {
            const char *env = getenv("XEMU_IOS_METAL_RELAXED_MATH");
            relaxed = !env || strcmp(env, "0");
            if (@available(iOS 18.0, macOS 15.0, *)) {
            } else {
                relaxed = 0;
            }
            fprintf(stderr, "xemu_ios: metal: shader math %s\n",
                    relaxed ? "relaxed" : "safe");
        }
        if (@available(iOS 18.0, macOS 15.0, *)) {
            options.mathMode = relaxed ? MTLMathModeRelaxed : MTLMathModeSafe;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }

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

/* Encode a pending whole clear of a depth image as a pass of its own */
static void resolve_clear(MtlBackend *backend, MtlImage *image)
{
    if (!image || (!image->pending_depth && !image->pending_stencil)) {
        return;
    }

    @autoreleasepool {
        MTL4RenderPassDescriptor *pass = new_pass();
        pass.depthAttachment.texture = image->texture;
        pass.depthAttachment.loadAction =
            image->pending_depth ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.depthAttachment.clearDepth = image->pending_depth_value;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = image->texture;
        pass.stencilAttachment.loadAction =
            image->pending_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.stencilAttachment.clearStencil = image->pending_stencil_value;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        image->pending_depth = image->pending_stencil = false;

        [begin_render(backend, pass) endEncoding];
    }
}

void mtl_backend_set_fold_clears(MtlBackend *backend, bool fold)
{
    backend->fold_clears = fold;
}

void mtl_image_clear_depth(MtlBackend *backend, MtlImage *image,
                           unsigned int x, unsigned int y, unsigned int width,
                           unsigned int height, bool clear_depth, float depth,
                           bool clear_stencil, unsigned int stencil)
{
    unsigned int which = (clear_depth ? 1 : 0) | (clear_stencil ? 2 : 0);
    if (!which) {
        return;
    }

    if (backend->fold_clears && x == 0 && y == 0 && width >= image->width &&
        height >= image->height) {
        /* The open pass draws into the image: later draws see the clear */
        if (backend->pass && backend->pass_depth == image->texture) {
            end_pass(backend);
        }
        if (clear_depth) {
            image->pending_depth = true;
            image->pending_depth_value = depth;
        }
        if (clear_stencil) {
            image->pending_stencil = true;
            image->pending_stencil_value = stencil & 0xff;
        }
        return;
    }
    resolve_clear(backend, image);

    @autoreleasepool {
        MTLGPUAddress depth_at;
        if (!main_const(backend, &depth, sizeof(depth), &depth_at)) {
            return;
        }

        MTL4RenderPassDescriptor *pass = new_pass();
        pass.depthAttachment.texture = image->texture;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = image->texture;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;

        id<MTL4RenderCommandEncoder> encoder = begin_render(backend, pass);
        unsigned int s = image->half_scale;
        MTLScissorRect scissor = {
            scaled(x, s), scaled(y, s),
            scaled(x + width, s) - scaled(x, s),
            scaled(y + height, s) - scaled(y, s),
        };
        [encoder setRenderPipelineState:backend->depth_fill_pipeline];
        [encoder setDepthStencilState:backend->depth_fill_states[which]];
        [encoder setStencilReferenceValue:stencil];
        [encoder setDepthClipMode:MTLDepthClipModeClamp];
        [encoder setScissorRect:scissor];
        [backend->main.vtable setAddress:depth_at atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
        [encoder endEncoding];
    }
}

static MTLVertexFormat vertex_format(unsigned int kind, unsigned int count)
{
    static const MTLVertexFormat formats[][4] = {
        [MTL_VERTEX_UBYTE_NORM] = {
            MTLVertexFormatUCharNormalized, MTLVertexFormatUChar2Normalized,
            MTLVertexFormatUChar3Normalized, MTLVertexFormatUChar4Normalized,
        },
        [MTL_VERTEX_SHORT_NORM] = {
            MTLVertexFormatShortNormalized, MTLVertexFormatShort2Normalized,
            MTLVertexFormatShort3Normalized, MTLVertexFormatShort4Normalized,
        },
        [MTL_VERTEX_SHORT] = {
            MTLVertexFormatShort, MTLVertexFormatShort2,
            MTLVertexFormatShort3, MTLVertexFormatShort4,
        },
        [MTL_VERTEX_FLOAT] = {
            MTLVertexFormatFloat, MTLVertexFormatFloat2,
            MTLVertexFormatFloat3, MTLVertexFormatFloat4,
        },
        [MTL_VERTEX_INT] = {
            MTLVertexFormatInt, MTLVertexFormatInt2,
            MTLVertexFormatInt3, MTLVertexFormatInt4,
        },
    };
    return formats[kind][(count - 1) & 3];
}

/* Index by the register encodings */
static const MTLBlendFactor blend_factors[16] = {
    MTLBlendFactorZero,
    MTLBlendFactorOne,
    MTLBlendFactorSourceColor,
    MTLBlendFactorOneMinusSourceColor,
    MTLBlendFactorSourceAlpha,
    MTLBlendFactorOneMinusSourceAlpha,
    MTLBlendFactorDestinationAlpha,
    MTLBlendFactorOneMinusDestinationAlpha,
    MTLBlendFactorDestinationColor,
    MTLBlendFactorOneMinusDestinationColor,
    MTLBlendFactorSourceAlphaSaturated,
    MTLBlendFactorZero,
    MTLBlendFactorBlendColor,
    MTLBlendFactorOneMinusBlendColor,
    MTLBlendFactorBlendAlpha,
    MTLBlendFactorOneMinusBlendAlpha,
};

static const MTLBlendOperation blend_operations[8] = {
    MTLBlendOperationSubtract,
    MTLBlendOperationReverseSubtract,
    MTLBlendOperationAdd,
    MTLBlendOperationMin,
    MTLBlendOperationMax,
    MTLBlendOperationReverseSubtract,
    MTLBlendOperationAdd,
    MTLBlendOperationAdd,
};

MtlPipeline *mtl_pipeline_create(MtlBackend *backend,
                                 const MtlPipelineDesc *info, char *error,
                                 size_t error_size)
{
    @autoreleasepool {
        MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
        for (unsigned int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
            if (info->attributes[i].kind == MTL_VERTEX_NONE) {
                continue;
            }
            layout.attributes[i].format = vertex_format(
                info->attributes[i].kind, info->attributes[i].count);
            layout.attributes[i].offset = 0;
            layout.attributes[i].bufferIndex = i;
            layout.layouts[i].stride = info->attributes[i].stride;
        }

        MTLRenderPipelineDescriptor *desc =
            [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = info->vertex->function;
        desc.fragmentFunction = info->fragment->function;
        desc.vertexDescriptor = layout;

        if (info->color_format != MTL_NO_COLOR) {
            MTLRenderPipelineColorAttachmentDescriptor *color =
                desc.colorAttachments[0];
            color.pixelFormat =
                pixel_format((MtlImageFormat)info->color_format);

            MTLColorWriteMask mask = MTLColorWriteMaskNone;
            if (info->color_write & MTL_CHANNEL_R) {
                mask |= MTLColorWriteMaskRed;
            }
            if (info->color_write & MTL_CHANNEL_G) {
                mask |= MTLColorWriteMaskGreen;
            }
            if (info->color_write & MTL_CHANNEL_B) {
                mask |= MTLColorWriteMaskBlue;
            }
            if (info->color_write & MTL_CHANNEL_A) {
                mask |= MTLColorWriteMaskAlpha;
            }
            color.writeMask = mask;

            if (info->blend) {
                color.blendingEnabled = YES;
                color.sourceRGBBlendFactor =
                    blend_factors[info->blend_sfactor & 15];
                color.sourceAlphaBlendFactor =
                    blend_factors[info->blend_sfactor & 15];
                color.destinationRGBBlendFactor =
                    blend_factors[info->blend_dfactor & 15];
                color.destinationAlphaBlendFactor =
                    blend_factors[info->blend_dfactor & 15];
                color.rgbBlendOperation =
                    blend_operations[info->blend_equation & 7];
                color.alphaBlendOperation =
                    blend_operations[info->blend_equation & 7];
            }
        }
        if (info->has_depth) {
            desc.depthAttachmentPixelFormat =
                MTLPixelFormatDepth32Float_Stencil8;
            desc.stencilAttachmentPixelFormat =
                MTLPixelFormatDepth32Float_Stencil8;
        }

        NSError *link_error = nil;
        id<MTLRenderPipelineState> state =
            [backend->device newRenderPipelineStateWithDescriptor:desc
                                                            error:&link_error];
        [desc release];

        if (!state) {
            snprintf(error, error_size, "%s",
                     link_error.localizedDescription.UTF8String);
            return NULL;
        }

        MtlPipeline *pipeline = calloc(1, sizeof(*pipeline));
        pipeline->state = state;
        return pipeline;
    }
}

void mtl_pipeline_destroy(MtlPipeline *pipeline)
{
    if (!pipeline) {
        return;
    }

    retire(g_backend, pipeline->state, false);
    free(pipeline);
}

static MTLStencilOperation stencil_operation(unsigned int op)
{
    /* The register encoding is Metal's order, starting from one */
    return op >= 1 && op <= 8 ? (MTLStencilOperation)(op - 1) :
                                MTLStencilOperationKeep;
}

MtlDepthState *mtl_depth_state_create(MtlBackend *backend,
                                      const MtlDepthDesc *info)
{
    @autoreleasepool {
        MTLDepthStencilDescriptor *desc =
            [[MTLDepthStencilDescriptor alloc] init];
        /* Compare functions are encoded in Metal's order */
        desc.depthCompareFunction =
            info->depth_test ? (MTLCompareFunction)(info->depth_func & 7) :
                               MTLCompareFunctionAlways;
        desc.depthWriteEnabled = info->depth_test && info->depth_write;

        if (info->stencil_test) {
            MTLStencilDescriptor *stencil = [[MTLStencilDescriptor alloc] init];
            stencil.stencilCompareFunction =
                (MTLCompareFunction)(info->stencil_func & 7);
            stencil.stencilFailureOperation = stencil_operation(info->op_fail);
            stencil.depthFailureOperation = stencil_operation(info->op_zfail);
            stencil.depthStencilPassOperation =
                stencil_operation(info->op_zpass);
            stencil.readMask = info->read_mask;
            stencil.writeMask = info->write_mask;
            desc.frontFaceStencil = stencil;
            desc.backFaceStencil = stencil;
            [stencil release];
        }

        id<MTLDepthStencilState> state =
            [backend->device newDepthStencilStateWithDescriptor:desc];
        [desc release];
        if (!state) {
            return NULL;
        }

        MtlDepthState *depth = calloc(1, sizeof(*depth));
        depth->state = state;
        return depth;
    }
}

void mtl_depth_state_destroy(MtlDepthState *state)
{
    if (!state) {
        return;
    }

    retire(g_backend, state->state, false);
    free(state);
}

static size_t ring_round(size_t size)
{
    return (size + RING_ALIGN - 1) & ~(size_t)(RING_ALIGN - 1);
}

bool mtl_ring_reserve(MtlBackend *backend, size_t size, unsigned int pieces)
{
    size_t needed = size + (size_t)pieces * RING_ALIGN;

    if (needed > RING_DRAW_SIZE) {
        return false;
    }
    if (backend->ring_offset + needed > RING_DRAW_SIZE) {
        mtl_backend_wait(backend);
    }
    return true;
}

void *mtl_ring_alloc(MtlBackend *backend, size_t size, size_t *offset)
{
    *offset = backend->ring_offset;
    backend->ring_offset += ring_round(size);
    return (char *)backend->ring.contents + *offset;
}

static bool begin_pass(MtlBackend *backend, const MtlDraw *draw)
{
    id<MTLTexture> color = draw->color ? draw->color->texture : nil;
    id<MTLTexture> depth = draw->depth ? draw->depth->texture : nil;

    if (backend->pass && backend->pass_color == color &&
        backend->pass_depth == depth) {
        return true;
    }
    if (backend->defer_submit &&
        backend->draws_since_submit >= backend->submit_draws) {
        /* The batch waited for this pass break */
        mtl_backend_flush(backend);
    } else {
        end_pass(backend);
    }

    @autoreleasepool {
        MTL4RenderPassDescriptor *desc = new_pass();
        /*
         * Every draw pass can count samples. Each segment gets a fresh,
         * zeroed slot per pass, so the slots must keep their values between
         * passes.
         */
        desc.visibilityResultBuffer = backend->visibility;
        desc.visibilityResultType = MTLVisibilityResultTypeAccumulate;
        if (color) {
            desc.colorAttachments[0].texture = color;
            desc.colorAttachments[0].loadAction = MTLLoadActionLoad;
            desc.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        if (depth) {
            MtlImage *image = draw->depth;
            desc.depthAttachment.texture = depth;
            desc.depthAttachment.loadAction =
                image->pending_depth ? MTLLoadActionClear : MTLLoadActionLoad;
            desc.depthAttachment.clearDepth = image->pending_depth_value;
            desc.depthAttachment.storeAction = MTLStoreActionStore;
            desc.stencilAttachment.texture = depth;
            desc.stencilAttachment.loadAction =
                image->pending_stencil ? MTLLoadActionClear :
                                         MTLLoadActionLoad;
            desc.stencilAttachment.clearStencil = image->pending_stencil_value;
            desc.stencilAttachment.storeAction = MTLStoreActionStore;
            image->pending_depth = image->pending_stencil = false;
        }

        id<MTL4RenderCommandEncoder> pass = lane_render(&backend->main, desc);
        if (!pass) {
            return false;
        }
        backend->pass = [pass retain];
        backend->pass_color = [color retain];
        backend->pass_depth = [depth retain];
        backend->pass_depth_slope = 0.0f;
        memset(&backend->state, 0, sizeof(backend->state));
        /* Hardware clamps depth instead of clipping */
        [pass setDepthClipMode:MTLDepthClipModeClamp];
    }
    return true;
}

void mtl_backend_set_submit(MtlBackend *backend, unsigned int draws,
                            bool defer)
{
    backend->submit_draws = MAX(draws, 1);
    backend->defer_submit = defer;
}

unsigned int mtl_backend_take_submits(MtlBackend *backend)
{
    unsigned int submits = backend->submits;
    backend->submits = 0;
    return submits;
}

bool mtl_backend_pass_targets(MtlBackend *backend, const MtlImage *color,
                              const MtlImage *depth)
{
    return backend->pass && color && depth &&
           backend->pass_color == color->texture &&
           backend->pass_depth == depth->texture;
}

/* After each draw: submit a full batch, or leave it for the pass break */
static void count_draw(MtlBackend *backend)
{
    unsigned int n = ++backend->draws_since_submit;

    if (n >= backend->submit_draws &&
        (!backend->defer_submit || n >= backend->submit_draws * 8)) {
        mtl_backend_flush(backend);
    }
}

void mtl_draw(MtlBackend *backend, const MtlDraw *draw)
{
    /* Nothing here makes autoreleased objects, so no pool per draw */
    if (!begin_pass(backend, draw)) {
        return;
    }

    id<MTL4RenderCommandEncoder> pass = backend->pass;
    Lane *lane = &backend->main;
    PassState *st = &backend->state;

    if (backend->pass_pipeline != draw->pipeline->state) {
        backend->pass_pipeline = draw->pipeline->state;
        [pass setRenderPipelineState:backend->pass_pipeline];
    }
    if (draw->depth) {
        if (st->depth_state != draw->depth_state->state) {
            st->depth_state = draw->depth_state->state;
            [pass setDepthStencilState:st->depth_state];
        }
        if (!st->stencil_set || st->stencil_ref != draw->stencil_ref) {
            st->stencil_set = true;
            st->stencil_ref = draw->stencil_ref;
            [pass setStencilReferenceValue:draw->stencil_ref];
        }
        if (backend->pass_depth_slope != draw->depth_slope) {
            backend->pass_depth_slope = draw->depth_slope;
            [pass setDepthBias:0.0f slopeScale:draw->depth_slope clamp:0.0f];
        }
    }
    bool counting = backend->pass_query >= 0 &&
                    backend->pass_segment == draw->query;
    if (draw->query && !counting && mtl_query_free(backend)) {
        unsigned int slot = backend->queries_taken++ % MTL_MAX_QUERIES;
        ((uint64_t *)backend->visibility.contents)[slot] = 0;
        backend->query_segments[slot] = draw->query;
        backend->pass_query = slot;
        backend->pass_segment = draw->query;
        [pass setVisibilityResultMode:MTLVisibilityResultModeCounting
                               offset:slot * sizeof(uint64_t)];
    } else if (!counting && backend->pass_query >= 0) {
        /* Not counting, or out of slots (the caller prevents that) */
        backend->pass_query = -1;
        [pass setVisibilityResultMode:MTLVisibilityResultModeDisabled
                               offset:0];
    }

    unsigned int s = draw->color ? draw->color->half_scale :
                                   draw->depth->half_scale;
    MTLViewport viewport = { 0, 0, draw->viewport_width * s / 2.0,
                             draw->viewport_height * s / 2.0, 0, 1 };
    if (!st->viewport_set || memcmp(&st->viewport, &viewport,
                                    sizeof(viewport))) {
        st->viewport_set = true;
        st->viewport = viewport;
        [pass setViewport:viewport];
    }
    MTLScissorRect scissor = {
        scaled(draw->scissor_x, s), scaled(draw->scissor_y, s),
        scaled(draw->scissor_x + draw->scissor_width, s) -
            scaled(draw->scissor_x, s),
        scaled(draw->scissor_y + draw->scissor_height, s) -
            scaled(draw->scissor_y, s),
    };
    if (!st->scissor_set || memcmp(&st->scissor, &scissor, sizeof(scissor))) {
        st->scissor_set = true;
        st->scissor = scissor;
        [pass setScissorRect:scissor];
    }
    if (!st->cull_set || st->cull != draw->cull) {
        st->cull_set = true;
        st->cull = draw->cull;
        [pass setCullMode:draw->cull == 1 ? MTLCullModeFront :
                          draw->cull == 2 ? MTLCullModeBack :
                                            MTLCullModeNone];
    }
    if (!st->winding_set || st->front_ccw != draw->front_ccw) {
        st->winding_set = true;
        st->front_ccw = draw->front_ccw;
        [pass setFrontFacingWinding:draw->front_ccw ?
                                        MTLWindingCounterClockwise :
                                        MTLWindingClockwise];
    }
    if (!st->fill_set || st->wireframe != draw->wireframe) {
        st->fill_set = true;
        st->wireframe = draw->wireframe;
        [pass setTriangleFillMode:draw->wireframe ? MTLTriangleFillModeLines :
                                                    MTLTriangleFillModeFill];
    }
    if (!st->blend_set ||
        memcmp(st->blend_color, draw->blend_color, sizeof(st->blend_color))) {
        st->blend_set = true;
        memcpy(st->blend_color, draw->blend_color, sizeof(st->blend_color));
        [pass setBlendColorRed:draw->blend_color[0]
                         green:draw->blend_color[1]
                          blue:draw->blend_color[2]
                         alpha:draw->blend_color[3]];
    }

    /* The argument tables are read when the draw is made, and keep the rest */
    MTLGPUAddress ring = backend->ring_gpu;
    for (unsigned int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
        MTLGPUAddress at = ring + draw->attribute_offsets[i];
        if ((draw->attributes & (1u << i)) && st->vertex_at[i] != at) {
            st->vertex_at[i] = at;
            [lane->vtable setAddress:at atIndex:i];
        }
    }
    if (draw->has_vertex_uniforms &&
        st->vertex_uniforms_at != ring + draw->vertex_uniforms) {
        st->vertex_uniforms_at = ring + draw->vertex_uniforms;
        [lane->vtable setAddress:st->vertex_uniforms_at
                         atIndex:MTL_VERTEX_UNIFORM_INDEX];
    }
    if (draw->has_fragment_uniforms &&
        st->fragment_uniforms_at != ring + draw->fragment_uniforms) {
        st->fragment_uniforms_at = ring + draw->fragment_uniforms;
        [lane->ftable setAddress:st->fragment_uniforms_at
                         atIndex:MTL_FRAGMENT_UNIFORM_INDEX];
    }
    for (unsigned int i = 0; i < MTL_NUM_TEXTURE_SLOTS; i++) {
        unsigned int kind = draw->samplers[i];
        if (kind != MTL_SAMPLER_NONE && kind <= MTL_SAMPLER_CUBE) {
            bool real = draw->textures[i] && draw->texture_samplers[i];
            MTLResourceID texture =
                real ? draw->textures[i]->gpu :
                       backend->dummy_textures[kind].gpuResourceID;
            MTLResourceID sampler = real ?
                                        draw->texture_samplers[i]->gpu :
                                        backend->dummy_sampler.gpuResourceID;
            if (!st->texture_set[i] || st->textures[i] != texture._impl) {
                st->textures[i] = texture._impl;
                [lane->ftable setTexture:texture
                                 atIndex:MTL_FIRST_TEXTURE_INDEX + i];
            }
            if (!st->texture_set[i] || st->samplers[i] != sampler._impl) {
                st->samplers[i] = sampler._impl;
                [lane->ftable setSamplerState:sampler
                                      atIndex:MTL_FIRST_TEXTURE_INDEX + i];
            }
            st->texture_set[i] = true;
        }
    }

    MTLPrimitiveType type =
        draw->primitive == MTL_PRIM_POINTS ? MTLPrimitiveTypePoint :
        draw->primitive == MTL_PRIM_LINES  ? MTLPrimitiveTypeLine :
                                             MTLPrimitiveTypeTriangle;
    if (draw->index_count) {
        [pass drawIndexedPrimitives:type
                         indexCount:draw->index_count
                          indexType:MTLIndexTypeUInt32
                        indexBuffer:ring + draw->index_offset
                  indexBufferLength:(NSUInteger)draw->index_count *
                                        sizeof(uint32_t)];
    } else {
        [pass drawPrimitives:type
                 vertexStart:draw->vertex_start
                 vertexCount:draw->vertex_count];
    }
    count_draw(backend);
}

unsigned int mtl_query_free(MtlBackend *backend)
{
    return MTL_MAX_QUERIES -
           (unsigned int)(backend->queries_taken - backend->queries_read);
}

static uint64_t queries_done(MtlBackend *backend)
{
    return __atomic_load_n(&backend->queries_done, __ATOMIC_ACQUIRE);
}

unsigned int mtl_query_read(MtlBackend *backend, uint32_t *segments,
                            uint64_t *counts)
{
    uint64_t done = queries_done(backend);
    const uint64_t *results = backend->visibility.contents;
    unsigned int n = 0;

    while (backend->queries_read < done) {
        unsigned int slot = backend->queries_read++ % MTL_MAX_QUERIES;
        segments[n] = backend->query_segments[slot];
        counts[n++] = results[slot];
    }
    return n;
}

static uint32_t query_segment_at(MtlBackend *backend, uint64_t index)
{
    return index < backend->queries_taken ?
               backend->query_segments[index % MTL_MAX_QUERIES] : UINT32_MAX;
}

uint32_t mtl_query_unread_segment(MtlBackend *backend)
{
    return query_segment_at(backend, backend->queries_read);
}

uint32_t mtl_query_unfinished_segment(MtlBackend *backend)
{
    return query_segment_at(backend, queries_done(backend));
}

uint32_t mtl_query_unsubmitted_segment(MtlBackend *backend)
{
    return query_segment_at(backend, backend->queries_submitted);
}

void mtl_backend_set_query_callback(MtlBackend *backend,
                                    void (*done)(void *opaque), void *opaque)
{
    backend->query_done = done;
    backend->query_opaque = opaque;
}

bool mtl_backend_supports_bc(MtlBackend *backend)
{
    return backend->supports_bc;
}

static MTLPixelFormat texture_format(MtlTexFormat format)
{
    switch (format) {
    case MTL_TEX_RGBA8:
        return MTLPixelFormatRGBA8Unorm;
    case MTL_TEX_RGBA8_SNORM:
        return MTLPixelFormatRGBA8Snorm;
    case MTL_TEX_B5G6R5:
        return MTLPixelFormatB5G6R5Unorm;
    case MTL_TEX_BGR5A1:
        return MTLPixelFormatBGR5A1Unorm;
    case MTL_TEX_R8:
        return MTLPixelFormatR8Unorm;
    case MTL_TEX_RG8:
        return MTLPixelFormatRG8Unorm;
    case MTL_TEX_R16:
        return MTLPixelFormatR16Unorm;
    case MTL_TEX_RG16:
        return MTLPixelFormatRG16Unorm;
    case MTL_TEX_R32_UINT:
        return MTLPixelFormatR32Uint;
    case MTL_TEX_BC1:
    case MTL_TEX_BC2:
    case MTL_TEX_BC3:
        /* Only reached when mtl_backend_supports_bc */
        if (@available(iOS 16.4, macOS 10.11, *)) {
            return format == MTL_TEX_BC1 ? MTLPixelFormatBC1_RGBA :
                   format == MTL_TEX_BC2 ? MTLPixelFormatBC2_RGBA :
                                           MTLPixelFormatBC3_RGBA;
        }
        return MTLPixelFormatInvalid;
    default:
        return MTLPixelFormatBGRA8Unorm;
    }
}

static MTLTextureSwizzle channel(uint8_t swizzle, MTLTextureSwizzle identity)
{
    switch (swizzle) {
    case MTL_SWIZZLE_ZERO:
        return MTLTextureSwizzleZero;
    case MTL_SWIZZLE_ONE:
        return MTLTextureSwizzleOne;
    case MTL_SWIZZLE_R:
        return MTLTextureSwizzleRed;
    case MTL_SWIZZLE_G:
        return MTLTextureSwizzleGreen;
    case MTL_SWIZZLE_B:
        return MTLTextureSwizzleBlue;
    case MTL_SWIZZLE_A:
        return MTLTextureSwizzleAlpha;
    default:
        return identity;
    }
}

static MTLTextureSwizzleChannels swizzle_channels(const uint8_t swizzle[4])
{
    return MTLTextureSwizzleChannelsMake(
        channel(swizzle[0], MTLTextureSwizzleRed),
        channel(swizzle[1], MTLTextureSwizzleGreen),
        channel(swizzle[2], MTLTextureSwizzleBlue),
        channel(swizzle[3], MTLTextureSwizzleAlpha));
}

static MtlTexture *wrap_texture(id<MTLTexture> texture)
{
    if (!texture) {
        return NULL;
    }
    MtlTexture *wrapper = calloc(1, sizeof(*wrapper));
    wrapper->texture = texture;
    wrapper->gpu = texture.gpuResourceID;
    return wrapper;
}

MtlTexture *mtl_texture_create(MtlBackend *backend, const MtlTextureDesc *info)
{
    @autoreleasepool {
        MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
        desc.textureType = info->type == MTL_TEXTURE_CUBE ? MTLTextureTypeCube :
                           info->type == MTL_TEXTURE_3D   ? MTLTextureType3D :
                                                            MTLTextureType2D;
        desc.pixelFormat = texture_format(info->format);
        desc.width = info->width;
        desc.height = info->height;
        desc.depth = info->type == MTL_TEXTURE_3D ? info->depth : 1;
        desc.mipmapLevelCount = info->levels;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        desc.swizzle = swizzle_channels(info->swizzle);

        id<MTLTexture> texture =
            [backend->device newTextureWithDescriptor:desc];
        [desc release];
        res_add(backend, texture);
        return wrap_texture(texture);
    }
}

void mtl_texture_write(MtlTexture *texture, unsigned int level,
                       unsigned int face, const void *data, unsigned int width,
                       unsigned int height, unsigned int depth,
                       size_t bytes_per_row, size_t bytes_per_image)
{
    bool volume = texture->texture.textureType == MTLTextureType3D;

    [texture->texture
        replaceRegion:MTLRegionMake3D(0, 0, 0, width, height,
                                      volume ? depth : 1)
          mipmapLevel:level
                slice:face
            withBytes:data
          bytesPerRow:bytes_per_row
        bytesPerImage:volume ? bytes_per_image : 0];
}

/* A view shares its image's memory, which is resident with the image */
MtlTexture *mtl_texture_from_image(MtlBackend *backend, MtlImage *image,
                                   const uint8_t swizzle[4])
{
    @autoreleasepool {
        id<MTLTexture> view = [image->texture
            newTextureViewWithPixelFormat:image->texture.pixelFormat
                              textureType:MTLTextureType2D
                                   levels:NSMakeRange(0, 1)
                                   slices:NSMakeRange(0, 1)
                                  swizzle:swizzle_channels(swizzle)];
        return wrap_texture(view);
    }
}

void mtl_texture_destroy(MtlTexture *texture)
{
    if (!texture) {
        return;
    }

    /* Textures made here are resident; views of an image's pixels are not */
    bool own = texture->texture.parentTexture == nil;
    retire(g_backend, texture->texture, own);
    free(texture);
}

void mtl_image_pack_depth(MtlBackend *backend, MtlImage *dst, MtlImage *depth,
                          bool float_depth, float w_scale)
{
    resolve_clear(backend, depth);
    @autoreleasepool {
        id<MTLRenderPipelineState> *pipeline;
        NSString *function;
        switch (dst->format) {
        case MTL_IMAGE_R32_UINT:
            pipeline = &backend->depth_pack_u32_pipeline;
            function = @"depth_pack_u32_fs";
            break;
        case MTL_IMAGE_R16:
            pipeline = &backend->depth_pack_r16_pipeline;
            function = @"depth_pack_r16_fs";
            break;
        default:
            pipeline = &backend->depth_pack_pipeline;
            function = @"depth_pack_fs";
            break;
        }
        if (!*pipeline) {
            *pipeline = new_pipeline(backend, function,
                                     pixel_format(dst->format),
                                     MTLColorWriteMaskAll);
        }
        if (!*pipeline || !depth->stencil) {
            return;
        }

        struct {
            uint32_t is_float;
            float w_scale;
        } encoding = { float_depth, w_scale };
        MTLGPUAddress encoding_at;
        if (!main_const(backend, &encoding, sizeof(encoding), &encoding_at)) {
            return;
        }

        MTL4RenderPassDescriptor *pass = new_pass();
        pass.colorAttachments[0].texture = dst->texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTL4RenderCommandEncoder> encoder = begin_render(backend, pass);
        [encoder setRenderPipelineState:*pipeline];
        [backend->main.ftable setTexture:depth->texture.gpuResourceID
                                 atIndex:0];
        [backend->main.ftable setTexture:depth->stencil.gpuResourceID
                                 atIndex:1];
        [backend->main.ftable setAddress:encoding_at atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
        [encoder endEncoding];
    }
}

bool mtl_texture_copy_from_image(MtlBackend *backend, MtlTexture *dst,
                                 unsigned int level, MtlImage *src,
                                 unsigned int flip)
{
    @autoreleasepool {
        id<MTLTexture> to = dst->texture;
        id<MTLTexture> from = src->texture;

        if (!to || !from || to.textureType != MTLTextureType2D ||
            level >= to.mipmapLevelCount ||
            to.pixelFormat != from.pixelFormat ||
            MAX(to.width >> level, 1) != src->width ||
            MAX(to.height >> level, 1) != src->height) {
            return false;
        }
        if (flip || src->half_scale > 2) {
            id<MTLTexture> small = resample_texture(backend, src);
            if (flip ? !flip_signs(backend, small, src, true, flip) :
                       !resample(backend, small, from, src, false)) {
                return false;
            }
            from = small;
        }
        id<MTL4ComputeCommandEncoder> blit = begin_compute(backend);
        [blit copyFromTexture:from
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(src->width, src->height, 1)
                    toTexture:to
             destinationSlice:0
             destinationLevel:level
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        return true;
    }
}

void mtl_image_copy(MtlBackend *backend, MtlImage *dst, MtlImage *src,
                    unsigned int flip)
{
    @autoreleasepool {
        if (flip && flip_signs(backend, dst->texture, src, false, flip)) {
            return;
        }
        id<MTL4ComputeCommandEncoder> blit = begin_compute(backend);
        [blit copyFromTexture:src->texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(src->texture.width,
                                          src->texture.height, 1)
                    toTexture:dst->texture
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    }
}

static MTLSamplerAddressMode address_mode(MtlBackend *backend,
                                          unsigned int mode)
{
    switch (mode) {
    case 1:
        return MTLSamplerAddressModeRepeat;
    case 2:
        return MTLSamplerAddressModeMirrorRepeat;
    case 4:
        return backend->supports_border_color ?
                   MTLSamplerAddressModeClampToBorderColor :
                   MTLSamplerAddressModeClampToEdge;
    default:
        return MTLSamplerAddressModeClampToEdge;
    }
}

MtlSampler *mtl_sampler_create(MtlBackend *backend, const MtlSamplerDesc *info)
{
    @autoreleasepool {
        MTLSamplerDescriptor *desc = [[MTLSamplerDescriptor alloc] init];
        /* Bound by resource ID in an argument table */
        desc.supportArgumentBuffers = YES;
        desc.minFilter = info->min_linear ? MTLSamplerMinMagFilterLinear :
                                            MTLSamplerMinMagFilterNearest;
        desc.magFilter = info->mag_linear ? MTLSamplerMinMagFilterLinear :
                                            MTLSamplerMinMagFilterNearest;
        desc.mipFilter = info->mip == 2 ? MTLSamplerMipFilterLinear :
                         info->mip == 1 ? MTLSamplerMipFilterNearest :
                                          MTLSamplerMipFilterNotMipmapped;
        desc.sAddressMode = address_mode(backend, info->address_u);
        desc.tAddressMode = address_mode(backend, info->address_v);
        desc.rAddressMode = address_mode(backend, info->address_w);
        desc.lodMinClamp = info->lod_min;
        desc.lodMaxClamp = info->lod_max;
        desc.maxAnisotropy = info->anisotropy ? info->anisotropy : 1;
        if (backend->supports_border_color) {
            desc.borderColor =
                info->border == 2 ? MTLSamplerBorderColorOpaqueWhite :
                info->border == 1 ? MTLSamplerBorderColorOpaqueBlack :
                                    MTLSamplerBorderColorTransparentBlack;
        }

        id<MTLSamplerState> state =
            [backend->device newSamplerStateWithDescriptor:desc];
        [desc release];
        if (!state) {
            return NULL;
        }

        MtlSampler *sampler = calloc(1, sizeof(*sampler));
        sampler->state = state;
        sampler->gpu = state.gpuResourceID;
        return sampler;
    }
}

void mtl_sampler_destroy(MtlSampler *sampler)
{
    if (!sampler) {
        return;
    }

    retire(g_backend, sampler->state, false);
    free(sampler);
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

/*
 * Same framing as the Vulkan presenter. An aspect of 0 stretches. With a
 * region, the framing is done inside that part of the target, the same as
 * it was when the layer itself was sized to it.
 */
static MTLViewport fit_viewport(double target_width, double target_height,
                                float aspect, const double *region)
{
    double origin_x = 0.0, origin_y = 0.0;
    if (region && region[2] > 0.0 && region[3] > 0.0) {
        origin_x = region[0] * target_width;
        origin_y = region[1] * target_height;
        target_width *= region[2];
        target_height *= region[3];
    }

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
    double height = aspect > 0.0f ? width / aspect : target_height * scale;
    if (aspect > 0.0f && height > target_height * scale) {
        height = target_height * scale;
        width = height * aspect;
    }

    MTLViewport viewport = {
        origin_x + (target_width - width) * align_x,
        origin_y + (target_height - height) * align_y,
        width, height, 0.0, 1.0,
    };
    return viewport;
}

/*
 * Moves the first @edge pixels of @frame out of the @viewport that it is drawn
 * into. Returns the part of @target to draw to, which cuts them off.
 */
static MTLScissorRect hide_edge(MTLViewport *viewport, id<MTLTexture> target,
                                id<MTLTexture> frame, unsigned int edge)
{
    double left = MAX(viewport->originX, 0.0);
    double top = MAX(viewport->originY, 0.0);
    double right = MIN(viewport->originX + viewport->width, target.width);
    double bottom = MIN(viewport->originY + viewport->height, target.height);
    MTLScissorRect shown = {
        lround(left), lround(top), lround(right) - lround(left),
        lround(bottom) - lround(top),
    };

    viewport->originX += viewport->width;
    viewport->originY += viewport->height;
    viewport->width *= (double)frame.width / (frame.width - edge);
    viewport->height *= (double)frame.height / (frame.height - edge);
    viewport->originX -= viewport->width;
    viewport->originY -= viewport->height;
    return shown;
}

/*
 * Presents into a new layer from now on. Its residency set holds the
 * drawables' textures, so both queues must have it.
 */
bool mtl_backend_set_layer(MtlBackend *backend, void *metal_layer)
{
    @autoreleasepool {
        CAMetalLayer *layer = (CAMetalLayer *)metal_layer;

        if (!layer || layer == backend->layer ||
            ![layer isKindOfClass:[CAMetalLayer class]]) {
            return false;
        }
        layer.device = backend->device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        add_layer_set(backend, layer);
        [layer retain];
        pthread_mutex_lock(&backend->drawable_lock);
        [backend->layer release];
        backend->layer = layer;
        pthread_mutex_unlock(&backend->drawable_lock);
        return true;
    }
}

void mtl_backend_layer_drawable_size(MtlBackend *backend, double *width,
                                     double *height)
{
    CGSize size = backend->layer ? backend->layer.drawableSize : CGSizeZero;

    *width = size.width;
    *height = size.height;
}

void *mtl_backend_acquire_drawable(MtlBackend *backend)
{
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [backend->layer nextDrawable];
        return drawable ? (void *)[drawable retain] : NULL;
    }
}

/* Same layout as OverlayParams in the shader */
typedef struct OverlayParams {
    float in_pos[2], out_pos[2], out_size[2], scale[2];
    float key[4], key_levels[4];
    uint32_t color_key;
    float frame_scale;
    uint32_t pad[2];
} OverlayParams;

void mtl_backend_set_fxaa(MtlBackend *backend, bool fxaa)
{
    retire(backend, backend->fxaa_pipeline, false);
    backend->fxaa_pipeline =
        fxaa ? new_pipeline(backend, @"fxaa_fs", MTLPixelFormatBGRA8Unorm,
                            MTLColorWriteMaskAll)
             : nil;
}

/*
 * A texture to present the frame from, without @edge pixels at its left and
 * top, reusing *texture if it fits. Rendered into by FXAA, or copied into.
 */
static id<MTLTexture> frame_texture(MtlBackend *backend,
                                    id<MTLTexture> *texture,
                                    id<MTLTexture> source, unsigned int edge)
{
    NSUInteger width = source.width - edge, height = source.height - edge;
    MTLPixelFormat format = backend->fxaa_pipeline ? MTLPixelFormatBGRA8Unorm
                                                   : source.pixelFormat;
    id<MTLTexture> frame = *texture;

    if (!frame || frame.width != width || frame.height != height ||
        frame.pixelFormat != format) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:format
                                         width:width
                                        height:height
                                     mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        if (backend->fxaa_pipeline) {
            desc.usage |= MTLTextureUsageRenderTarget;
        }
        desc.storageMode = MTLStorageModePrivate;
        retire(backend, frame, true);
        frame = [backend->device newTextureWithDescriptor:desc];
        res_add(backend, frame);
        *texture = frame;
    }
    return frame;
}

/* Draws the controls over what the encoder has drawn (present passes) */
static void draw_skin(MtlBackend *backend, Lane *lane,
                      id<MTL4RenderCommandEncoder> encoder,
                      double target_width, double target_height,
                      ConstArena *arena)
{
    if (!backend->skin_pipeline) {
        return;
    }
    pthread_mutex_lock(&backend->skin_lock);
    bool pipeline_set = false;
    for (unsigned int i = 0; i < backend->skin_count; i++) {
        const MtlSkinQuad *q = &backend->skin_quads[i];
        id<MTLTexture> texture = q->texture < MTL_SKIN_MAX_QUADS ?
                                     backend->skin_textures[q->texture] : nil;
        MTLGPUAddress alpha_at;
        float alpha = q->alpha;
        if (!texture || q->alpha <= 0.0f || q->w <= 0.0f || q->h <= 0.0f ||
            !arena_alloc(arena, &alpha, sizeof(alpha), &alpha_at)) {
            continue;
        }
        if (!pipeline_set) {
            [encoder setRenderPipelineState:backend->skin_pipeline];
            pipeline_set = true;
        }
        MTLViewport viewport = {
            q->x * target_width, q->y * target_height,
            q->w * target_width, q->h * target_height, 0.0, 1.0,
        };
        [encoder setViewport:viewport];
        [lane->ftable setTexture:texture.gpuResourceID atIndex:0];
        [lane->ftable setAddress:alpha_at atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
    }
    pthread_mutex_unlock(&backend->skin_lock);
}

void mtl_backend_skin_upload(MtlBackend *backend, unsigned int index,
                             const void *pixels, unsigned int width,
                             unsigned int height, unsigned int stride)
{
    if (index >= MTL_SKIN_MAX_QUADS) {
        return;
    }
    @autoreleasepool {
        id<MTLTexture> texture = nil;
        if (pixels && width && height) {
            MTLTextureDescriptor *desc = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                             width:width
                                            height:height
                                         mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            texture = [backend->device newTextureWithDescriptor:desc];
            [texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                       mipmapLevel:0
                         withBytes:pixels
                       bytesPerRow:stride];
            res_add(backend, texture);
        }
        pthread_mutex_lock(&backend->skin_lock);
        id<MTLTexture> old = backend->skin_textures[index];
        backend->skin_textures[index] = texture;
        pthread_mutex_unlock(&backend->skin_lock);
        /* A present may be drawing with the old one */
        retire(backend, old, true);
    }
}

void mtl_backend_set_skin_quads(MtlBackend *backend, const MtlSkinQuad *quads,
                                unsigned int count)
{
    pthread_mutex_lock(&backend->skin_lock);
    backend->skin_count = MIN(count, MTL_SKIN_MAX_QUADS);
    memcpy(backend->skin_quads, quads,
           backend->skin_count * sizeof(*quads));
    pthread_mutex_unlock(&backend->skin_lock);
}

static void encode_fxaa(MtlBackend *backend, Lane *lane, id<MTLTexture> dst,
                        id<MTLTexture> source)
{
    MTL4RenderPassDescriptor *pass = new_pass();
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTL4RenderCommandEncoder> encoder = lane_render(lane, pass);
    /* dst may lack an edge at the left and the top (frame_texture) */
    [encoder setViewport:(MTLViewport){ (double)dst.width - source.width,
                                        (double)dst.height - source.height,
                                        source.width, source.height, 0.0,
                                        1.0 }];
    [encoder setRenderPipelineState:backend->fxaa_pipeline];
    [lane->ftable setTexture:source.gpuResourceID atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                vertexStart:0
                vertexCount:3];
    [encoder endEncoding];
}

/* draw_skin for a plain Metal encoder (the classic backend's version) */
static void draw_skin_legacy(MtlBackend *backend,
                             id<MTLRenderCommandEncoder> encoder,
                             double target_width, double target_height)
{
    if (!backend->skin_pipeline) {
        return;
    }
    pthread_mutex_lock(&backend->skin_lock);
    bool pipeline_set = false;
    for (unsigned int i = 0; i < backend->skin_count; i++) {
        const MtlSkinQuad *q = &backend->skin_quads[i];
        id<MTLTexture> texture = q->texture < MTL_SKIN_MAX_QUADS ?
                                     backend->skin_textures[q->texture] : nil;
        if (!texture || q->alpha <= 0.0f || q->w <= 0.0f || q->h <= 0.0f) {
            continue;
        }
        if (!pipeline_set) {
            [encoder setRenderPipelineState:backend->skin_pipeline];
            pipeline_set = true;
        }
        MTLViewport viewport = {
            q->x * target_width, q->y * target_height,
            q->w * target_width, q->h * target_height, 0.0, 1.0,
        };
        float alpha = q->alpha;
        [encoder setViewport:viewport];
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentBytes:&alpha length:sizeof(alpha) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
    }
    pthread_mutex_unlock(&backend->skin_lock);
}

/*
 * A present pass on the plain command queue, for the frame the main lane has
 * finished at event value ready. The command buffer keeps what it uses alive
 * and resident.
 */
static id<MTLRenderCommandEncoder>
begin_legacy_present(id<MTLCommandBuffer> commands, id<MTLTexture> target)
{
    MTLRenderPassDescriptor *pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    return [commands renderCommandEncoderWithDescriptor:pass];
}

/*
 * Commit it, and present unless the caller does; done runs once the GPU has
 * finished. Returns the id for note_handed_over.
 */
static uint64_t commit_legacy_present(MtlBackend *backend,
                                      id<MTLCommandBuffer> commands,
                                      id<CAMetalDrawable> drawable,
                                      uint64_t ready, bool present,
                                      double flip, bool repeat,
                                      void (^done)(void))
{
    uint64_t screen_seq = begin_screen_time(backend, flip, repeat);
    handler_enter(backend);
    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        note_presented(backend, shown.presentedTime);
        note_screen_time(backend, screen_seq, 0.0, shown.presentedTime);
        handler_leave(backend);
    }];
    if (present) {
        [commands presentDrawable:drawable];
    }
    bool copy_done = main_done(backend, ready);
    double committed = CACurrentMediaTime();
    MtlBackend *owner = backend;
    handler_enter(backend);
    [commands addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        count_present_time(owner, committed, cb.GPUStartTime, cb.GPUEndTime,
                           copy_done);
        note_screen_time(owner, screen_seq, cb.GPUEndTime, 0.0);
        if (cb.error) {
            STAT_ADD(owner, errors, 1);
            if (__atomic_fetch_add(&owner->command_errors, 1,
                                   __ATOMIC_RELAXED) < 8) {
                fprintf(stderr,
                        "xemu_ios: metal4: present command buffer failed: "
                        "%s\n",
                        cb.error.localizedDescription.UTF8String);
            }
        }
        done();
        handler_leave(owner);
    }];
    [commands commit];
    return screen_seq;
}

/*
 * mtl_backend_present_drawable on the plain queue. It reads the frame and the
 * video directly, so it waits for the main lane's work so far, and what the
 * main lane is given next waits for it. Both waits are on the GPU.
 */
static void direct_present_legacy(MtlBackend *backend,
                                  id<CAMetalDrawable> drawable,
                                  id<MTLTexture> frame, id<MTLTexture> video,
                                  const OverlayParams *params, float aspect,
                                  const double *region, unsigned int edge)
{
    mtl_backend_flush(backend);
    uint64_t ready = backend->main.submitted;

    id<MTLCommandBuffer> commands = [backend->legacy_present commandBuffer];
    [commands encodeWaitForEvent:backend->main.event value:ready];

    id<MTLTexture> target = drawable.texture;
    id<MTLRenderCommandEncoder> encoder =
        begin_legacy_present(commands, target);
    if (frame) {
        MTLViewport viewport =
            fit_viewport(target.width, target.height, aspect, region);
        if (edge) {
            [encoder
                setScissorRect:hide_edge(&viewport, target, frame, edge)];
        }
        [encoder setViewport:viewport];
        [encoder setRenderPipelineState:video ? backend->overlay_pipeline :
                                                backend->display_pipeline];
        [encoder setFragmentTexture:frame atIndex:0];
        if (video) {
            [encoder setFragmentTexture:video atIndex:1];
            [encoder setFragmentBytes:params length:sizeof(*params) atIndex:0];
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
        if (edge) {
            [encoder setScissorRect:(MTLScissorRect){ 0, 0, target.width,
                                                      target.height }];
        }
    }
    draw_skin_legacy(backend, encoder, target.width, target.height);
    [encoder endEncoding];

    id<MTLSharedEvent> event = backend->legacy_event;
    uint64_t value = ++backend->legacy_value;
    [commands encodeSignalEvent:event value:value];
    commit_legacy_present(backend, commands, drawable, ready, true, 0.0,
                          false, ^{
        /* A failed command buffer may not signal: never hang the main lane */
        if (event.signaledValue < value) {
            event.signaledValue = value;
        }
    });
    [backend->main.queue waitForEvent:event value:value];
}

bool mtl_backend_present_drawable(MtlBackend *backend, void *handle,
                                  MtlImage *image, float aspect,
                                  const double *region,
                                  const MtlOverlay *overlay,
                                  bool *wait_for_gpu)
{
    *wait_for_gpu = false;
    if (!handle) {
        return false;
    }

    @autoreleasepool {
        id<CAMetalDrawable> drawable = (id<CAMetalDrawable>)handle;
        Lane *lane = &backend->main;

        /* May wait for the GPU: before anything is being encoded */
        ConstArena *arena = consts_reserve(backend, PRESENT_CONST_NEED);
        end_pass(backend);

        /* Video frames are left alone: the overlay keys on their pixels */
        id<MTLTexture> smoothed = nil;
        if (image && backend->fxaa_pipeline &&
            !(overlay && overlay->video)) {
            smoothed =
                frame_texture(backend, &backend->fxaa_texture, image->texture,
                              mtl_uncovered_edge(image->half_scale));
            if (smoothed) {
                encode_fxaa(backend, lane, smoothed, image->texture);
            }
        }

        MTLGPUAddress params_at = 0;
        OverlayParams params;
        bool use_overlay = image && overlay && overlay->video &&
                           backend->overlay_pipeline;
        if (use_overlay) {
            params = (OverlayParams){
                .in_pos = { overlay->in_pos[0], overlay->in_pos[1] },
                .out_pos = { overlay->out_pos[0], overlay->out_pos[1] },
                .out_size = { overlay->out_size[0], overlay->out_size[1] },
                .scale = { overlay->scale[0], overlay->scale[1] },
                .key = { overlay->key[0], overlay->key[1], overlay->key[2],
                         0 },
                .key_levels = { overlay->key_levels[0], overlay->key_levels[1],
                                overlay->key_levels[2], 0 },
                .color_key = overlay->color_key,
                .frame_scale = image->half_scale / 2.0f,
            };
        }

        /* Still to be left out: not with video, placed in the frame */
        unsigned int edge = image && !use_overlay && !smoothed ?
                                mtl_uncovered_edge(image->half_scale) :
                                0;

        if (backend->present_legacy) {
            direct_present_legacy(backend, drawable,
                                  smoothed ? smoothed :
                                  image    ? image->texture : nil,
                                  use_overlay ? overlay->video->texture : nil,
                                  &params, aspect, region, edge);
            [drawable release]; /* The command buffer has it now */
            *wait_for_gpu = !backend->frame_ahead;
            return true;
        }
        if (use_overlay) {
            use_overlay = arena_alloc(arena, &params, sizeof(params),
                                      &params_at);
        }

        id<MTLTexture> target = drawable.texture;
        MTL4RenderPassDescriptor *pass = new_pass();
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        id<MTL4RenderCommandEncoder> encoder = lane_render(lane, pass);
        if (!encoder) {
            [drawable release];
            return false;
        }

        if (image) {
            MTLViewport viewport =
                fit_viewport(target.width, target.height, aspect, region);
            if (edge) {
                [encoder setScissorRect:hide_edge(&viewport, target,
                                                  image->texture, edge)];
            }
            [encoder setViewport:viewport];
            if (use_overlay) {
                [encoder setRenderPipelineState:backend->overlay_pipeline];
                [lane->ftable setTexture:overlay->video->texture.gpuResourceID
                                 atIndex:1];
                [lane->ftable setAddress:params_at atIndex:0];
            } else {
                [encoder setRenderPipelineState:backend->display_pipeline];
            }
            [lane->ftable setTexture:(smoothed ? smoothed :
                                                 image->texture).gpuResourceID
                             atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
            if (edge) {
                [encoder setScissorRect:(MTLScissorRect){ 0, 0, target.width,
                                                          target.height }];
            }
        }
        draw_skin(backend, lane, encoder, target.width, target.height, arena);

        [encoder endEncoding];
        /* presentedTime is 0 when the drawable never reached the screen */
        handler_enter(backend);
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            note_presented(backend, shown.presentedTime);
            handler_leave(backend);
        }];
        /* The flush waits for the drawable, then presents it and lets go */
        backend->pending_drawable = drawable;

        /*
         * By default the CPU waits for the GPU after this, as the Vulkan
         * renderer does (the caller does it). With frame ahead, only the end
         * of a guest frame waits.
         */
        mtl_backend_flush(backend);
        *wait_for_gpu = !backend->frame_ahead;
        return true;
    }
}

void mtl_backend_take_late_stats(MtlBackend *backend, unsigned int *presented,
                                 unsigned int *skipped)
{
    *presented = __atomic_exchange_n(&backend->late_presented, 0,
                                     __ATOMIC_RELAXED);
    *skipped = __atomic_exchange_n(&backend->late_skipped, 0,
                                   __ATOMIC_RELAXED);
}

static void late_release_slot(MtlBackend *backend, int slot)
{
    if (slot >= 0) {
        __atomic_sub_fetch(&backend->late_users[slot], 1, __ATOMIC_RELEASE);
    }
}

/*
 * A late present on the plain command queue; it waits on the GPU for the
 * frame's copy. Takes over the reference to frame and the hold on slot. With a
 * gate it opens that after drawing, and gives the frame to iOS a set time after
 * the flip.
 */
static void late_present_legacy(MtlBackend *backend,
                                id<CAMetalDrawable> drawable,
                                id<MTLTexture> frame, int slot,
                                uint64_t ready, float aspect,
                                const double *region, uint64_t gate,
                                double flip, bool repeat)
{
    id<MTLCommandBuffer> commands = [backend->legacy_present commandBuffer];
    [commands encodeWaitForEvent:backend->main.event value:ready];

    id<MTLTexture> target = drawable.texture;
    id<MTLRenderCommandEncoder> encoder =
        begin_legacy_present(commands, target);
    if (frame) {
        [encoder setViewport:fit_viewport(target.width, target.height, aspect,
                                          region)];
        [encoder setRenderPipelineState:backend->display_pipeline];
        [encoder setFragmentTexture:frame atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:3];
    }
    draw_skin_legacy(backend, encoder, target.width, target.height);
    [encoder endEncoding];

    if (gate) {
        [commands encodeSignalEvent:backend->gate_event value:gate];
    }
    uint64_t screen_seq = commit_legacy_present(
        backend, commands, drawable, ready, !gate, flip, repeat, ^{
        if (gate) {
            open_gate(backend, gate);
        }
        late_release_slot(backend, slot);
        [frame release];
    });
    if (!gate) {
        return;
    }
    __atomic_store_n(&backend->gate_drawn, gate, __ATOMIC_RELEASE);

    xemu_ios_frame_lock_wait(flip);
    bool drawn = commands.status >= MTLCommandBufferStatusCompleted;
    xemu_ios_frame_lock_ready(flip, drawn);
    if (!drawn) {
        /* From then on, iOS waits for the drawing to finish */
        [commands waitUntilScheduled];
    }
    note_handed_over(backend, screen_seq);
    [drawable present];
}

/*
 * On drawable_queue, once per request: takes a drawable, then presents the
 * newest frame asked for (if it was not shown yet). Requests that find
 * nothing new count as replaced.
 */
static void late_present_now(MtlBackend *backend)
{
    @autoreleasepool {
        pthread_mutex_lock(&backend->late_lock);
        bool fresh = backend->late_latest.seq != backend->late_shown_seq;
        bool repeat = backend->late_latest.repeat;
        uint64_t ready = backend->late_latest.ready_value;
        uint64_t gate = backend->late_latest.gate;
        pthread_mutex_unlock(&backend->late_lock);
        if (!fresh) {
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }

        double flip = repeat ? 0.0 : xemu_ios_frame_lock_take_flip();
        if (!gate) {
            xemu_ios_frame_lock_wait(flip);
            xemu_ios_frame_lock_ready(flip, main_done(backend, ready));
        }
        if (xemu_ios_frame_lock_leave_out(flip)) {
            if (gate) {
                open_gate(backend, gate);
            }
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }

        pthread_mutex_lock(&backend->drawable_lock);
        CAMetalLayer *layer = [backend->layer retain];
        pthread_mutex_unlock(&backend->drawable_lock);
        /* May wait for iOS to hand one back: this queue, not the GPU thread */
        uint64_t wait_start = now_ns();
        id<CAMetalDrawable> drawable = layer ? [layer nextDrawable] : nil;
        uint64_t waited = now_ns() - wait_start;
        STAT_ADD(backend, late_drawable_ns, waited);
        stat_max(&backend->stats.late_drawable_max, waited);
        [layer release];
        if (!drawable) {
            if (gate) {
                open_gate(backend, gate);
            }
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }
        xemu_ios_frame_lock_drawable(flip, waited / 1000);

        /* The newest frame now, which may have come in while waiting */
        pthread_mutex_lock(&backend->late_lock);
        if (backend->late_latest.seq == backend->late_shown_seq) {
            pthread_mutex_unlock(&backend->late_lock);
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return; /* An unpresented drawable just goes back to the layer */
        }
        id<MTLTexture> frame = [backend->late_latest.frame retain];
        int slot = backend->late_latest.slot;
        ready = backend->late_latest.ready_value;
        if (backend->late_latest.gate != gate) {
            /* A newer copy, behind the gate of the first */
            open_gate(backend, gate);
            gate = backend->late_latest.gate;
        }
        uint64_t requested = backend->late_latest.requested_ns;
        float aspect = backend->late_latest.aspect;
        double region[4];
        memcpy(region, backend->late_latest.region, sizeof(region));
        bool has_region = backend->late_latest.has_region;
        repeat = backend->late_latest.repeat;
        backend->late_shown_seq = backend->late_latest.seq;
        if (slot >= 0) {
            __atomic_add_fetch(&backend->late_users[slot], 1,
                               __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&backend->late_lock);

        if (backend->present_legacy) {
            late_present_legacy(backend, drawable, frame, slot, ready, aspect,
                                has_region ? region : NULL, gate, flip,
                                repeat);
            __atomic_fetch_add(&backend->late_presented, 1,
                               __ATOMIC_RELAXED);
            uint64_t latency = now_ns() - requested;
            STAT_ADD(backend, late_runs, 1);
            STAT_ADD(backend, late_start_ns, latency);
            stat_max(&backend->stats.late_start_max, latency);
            return;
        }

        id<MTLTexture> target = drawable.texture;
        MTL4RenderPassDescriptor *pass = new_pass();
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        Lane *lane = &backend->present;
        lane_open(lane);
        ConstArena arena = {
            (uint8_t *)backend->present_consts.contents +
                lane->open_index * PRESENT_CONST_SLICE,
            backend->present_consts.gpuAddress +
                lane->open_index * PRESENT_CONST_SLICE,
            PRESENT_CONST_SLICE, 0,
        };
        id<MTL4RenderCommandEncoder> encoder = lane_render(lane, pass);
        if (frame) {
            [encoder setViewport:fit_viewport(target.width, target.height,
                                              aspect,
                                              has_region ? region : NULL)];
            [encoder setRenderPipelineState:backend->display_pipeline];
            [lane->ftable setTexture:frame.gpuResourceID atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }
        draw_skin(backend, lane, encoder, target.width, target.height, &arena);
        [encoder endEncoding];

        uint64_t screen_seq = begin_screen_time(backend, flip, repeat);
        handler_enter(backend);
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            note_presented(backend, shown.presentedTime);
            note_screen_time(backend, screen_seq, 0.0, shown.presentedTime);
            handler_leave(backend);
        }];
        res_sync(backend);
        /* The GPU, not this thread, waits for the frame's copy */
        [lane->queue waitForEvent:backend->main.event value:ready];
        lane_commit_timed(backend, lane, drawable, screen_seq,
                          main_done(backend, ready));
        bool when_done = backend->present_when_done;
        if (!when_done) {
            [drawable present];
        }
        __atomic_fetch_add(&backend->late_presented, 1, __ATOMIC_RELAXED);

        uint64_t latency = now_ns() - requested;
        STAT_ADD(backend, late_runs, 1);
        STAT_ADD(backend, late_start_ns, latency);
        stat_max(&backend->stats.late_start_max, latency);

        /* The copy is free again once the present lane is done with it */
        uint64_t done = lane->submitted;
        MtlBackend *owner = backend;
        handler_enter(backend);
        [lane->event notifyListener:backend->listener
                            atValue:done
                              block:^(id<MTLSharedEvent> event,
                                      uint64_t value) {
            if (when_done) {
                /* The block keeps the drawable until here */
                [drawable present];
            }
            late_release_slot(owner, slot);
            retire(owner, frame, false);
            handler_leave(owner);
        }];
    }
}

bool mtl_backend_present_late(MtlBackend *backend, MtlImage *image,
                              float aspect, const double *region,
                              bool *wait_for_gpu)
{
    *wait_for_gpu = false;
    backend->late_repeatable = false;

    @autoreleasepool {
        id<MTLTexture> frame = nil;
        end_pass(backend);
        open_commands(backend);

        int slot = -1;
        if (image) {
            for (unsigned int k = 0; k < LATE_SLOTS; k++) {
                unsigned int s = (backend->late_next + k) % LATE_SLOTS;
                if (!__atomic_load_n(&backend->late_users[s],
                                     __ATOMIC_ACQUIRE)) {
                    slot = s;
                    break;
                }
            }
            if (slot < 0) {
                /* Every copy is still on its way to the screen */
                __atomic_fetch_add(&backend->late_skipped, 1,
                                   __ATOMIC_RELAXED);
                STAT_ADD(backend, late_full, 1);
                mtl_backend_flush(backend);
                *wait_for_gpu = !backend->frame_ahead;
                return true;
            }
            backend->late_next = (slot + 1) % LATE_SLOTS;
            id<MTLTexture> source = image->texture;
            unsigned int edge = mtl_uncovered_edge(image->half_scale);
            id<MTLTexture> copy = frame_texture(
                backend, &backend->late_textures[slot], source, edge);
            if (!copy) {
                return false;
            }
            /* Ordered after the frame's draws, before anything later */
            if (backend->fxaa_pipeline) {
                encode_fxaa(backend, &backend->main, copy, source);
            } else {
                id<MTL4ComputeCommandEncoder> blit = begin_compute(backend);
                [blit copyFromTexture:source
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:MTLOriginMake(edge, edge, 0)
                           sourceSize:MTLSizeMake(copy.width, copy.height, 1)
                            toTexture:copy
                     destinationSlice:0
                     destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
            }
            frame = copy;
        }

        /* The CPU still waits for the GPU as before (caller), unless ahead */
        mtl_backend_flush(backend);
        *wait_for_gpu = !backend->frame_ahead;

        /*
         * The next frame's work waits for this one's present pass, but not
         * long for its commit, which may have to wait for a drawable.
         */
        uint64_t gate = 0;
        if (backend->present_legacy && backend->gate_event &&
            xemu_ios_frame_lock_waits()) {
            gate = ++backend->gate_value;
            [backend->main.queue waitForEvent:backend->gate_event value:gate];
        }

        /* This frame is now the newest; the one it replaces lets go */
        pthread_mutex_lock(&backend->late_lock);
        id<MTLTexture> old_frame = backend->late_latest.frame;
        int old_slot = backend->late_latest.slot;
        if (slot >= 0) {
            __atomic_add_fetch(&backend->late_users[slot], 1,
                               __ATOMIC_RELEASE);
        }
        backend->late_latest.frame = [frame retain];
        backend->late_latest.slot = slot;
        backend->late_latest.ready_value = backend->main.submitted;
        backend->late_latest.gate = gate;
        backend->late_latest.seq =
            __atomic_add_fetch(&backend->late_seq, 1, __ATOMIC_RELAXED);
        backend->late_latest.requested_ns = now_ns();
        backend->late_latest.aspect = aspect;
        backend->late_latest.repeat = false;
        backend->late_latest.has_region =
            region && region[2] > 0.0 && region[3] > 0.0;
        if (backend->late_latest.has_region) {
            memcpy(backend->late_latest.region, region,
                   sizeof(backend->late_latest.region));
        }
        pthread_mutex_unlock(&backend->late_lock);
        late_release_slot(backend, old_slot);
        [old_frame release];
        backend->late_repeatable = frame != nil;

        MtlBackend *owner = backend;
        dispatch_async(backend->drawable_queue, ^{
            late_present_now(owner);
        });
        if (gate) {
            handler_enter(backend);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, GATE_NS),
                           backend->event_queue, ^{
                /* Once it is committed, the GPU opens the gate itself */
                if (__atomic_load_n(&owner->gate_drawn, __ATOMIC_ACQUIRE) <
                    gate) {
                    open_gate(owner, gate);
                    STAT_ADD(owner, gates_forced, 1);
                }
                handler_leave(owner);
            });
        }
        return true;
    }
}

bool mtl_backend_present_late_again(MtlBackend *backend)
{
    if (!backend->late_repeatable) {
        return false;
    }

    /* Newest still, so its copy is held; only the present is new */
    pthread_mutex_lock(&backend->late_lock);
    backend->late_latest.seq =
        __atomic_add_fetch(&backend->late_seq, 1, __ATOMIC_RELAXED);
    backend->late_latest.requested_ns = now_ns();
    backend->late_latest.repeat = true;
    pthread_mutex_unlock(&backend->late_lock);

    dispatch_async(backend->drawable_queue, ^{
        late_present_now(backend);
    });
    return true;
}

bool mtl_backend_present(MtlBackend *backend, MtlImage *image, float aspect)
{
    bool wait_for_gpu;
    bool ok = mtl_backend_present_drawable(
        backend, mtl_backend_acquire_drawable(backend), image, aspect, NULL,
        NULL, &wait_for_gpu);
    if (wait_for_gpu) {
        mtl_backend_wait(backend);
    }
    return ok;
}

/* The classic backend's GPU pass profiler is not available here */
void mtl_backend_gpu_profile_report(MtlBackend *backend, double seconds)
{
    if (!backend->profile_note) {
        backend->profile_note = true;
        fprintf(stderr,
                "xemu_ios: metal: the GPU pass profiler is not available on "
                "the Metal 4 backend (XEMU_IOS_METAL_API=classic has it)\n");
    }
}

#else /* no Metal 4 in the SDK */

#include <stdbool.h>

bool mtl4_backend_supported(void);
void *mtl4_backend_create(void *metal_layer, void *vram, size_t vram_size,
                          const char **error);

bool mtl4_backend_supported(void)
{
    return false;
}

void *mtl4_backend_create(void *metal_layer, void *vram, size_t vram_size,
                          const char **error)
{
    *error = "built without the Metal 4 SDK";
    return NULL;
}

#endif
