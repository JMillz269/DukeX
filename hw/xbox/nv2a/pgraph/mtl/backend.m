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

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* This backend's functions are mtl_classic_*; backend-select.c picks one */
#include "backend-names-classic.h"
#include "backend.h"
#include "ui/xemu-ios-frame-lock.h"
#include "translate.h"

#define CHANNEL_MASKS 16
#define RING_SIZE (32 * 1024 * 1024)
#define RING_ALIGN 256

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
};

struct MtlSampler {
    id<MTLSamplerState> state;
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

/*
 * GPU pass profiler: with the profiler on (XEMU_IOS_TCG_PROFILE=1, or
 * XEMU_IOS_GPU_PROFILE=1 alone), every render pass gets GPU timestamps at
 * the start and end of its vertex and fragment stages (Apple GPUs sample at
 * stage boundaries). Completion handlers add them up by pass kind and by
 * pass shape (targets, sizes, formats, load actions); the renderer prints
 * them every 5 s. Blits are not timed: the rest of the command buffer time.
 */
enum {
    PASS_DRAW,
    PASS_CLEAR,      /* whole color clear */
    PASS_FILL,       /* partial color clear (fill shader) */
    PASS_DEPTH_CLEAR,
    PASS_DEPTH_INIT, /* new depth buffer defined */
    PASS_PACK,       /* depth packed for a texture or write-back */
    PASS_PRESENT,
    PASS_KINDS
};
static const char *const pass_kind_names[PASS_KINDS] = {
    "draw", "clear", "fill", "depth_clear", "depth_init", "pack", "present",
};

/*
 * Slots in flight, 4 timestamps each. A sample buffer holds at most 32 KiB
 * (4096 timestamps) on iOS, so the ring spans several.
 */
#define PROF_PASSES_PER_BUFFER 1024
#define PROF_BUFFERS 4
#define PROF_PASSES (PROF_PASSES_PER_BUFFER * PROF_BUFFERS)
#define PROF_SHAPES 48

/* The largest texture side on the GPUs this runs on */
#define MAX_TEXTURE_SIZE 16384

typedef struct ProfPass {
    uint8_t kind;
    bool has_color, has_depth, color_load, depth_load;
    uint16_t color_format;
    uint16_t width, height; /* of the color target, else the depth */
    uint16_t depth_width, depth_height;
    uint32_t draws;
} ProfPass;

typedef struct ProfShape {
    ProfPass shape; /* draws unused */
    unsigned int passes, draws;
    double frag, vert; /* GPU ticks */
} ProfShape;

typedef struct GpuProf {
    id<MTLCounterSampleBuffer> samples[PROF_BUFFERS];
    ProfPass pass[PROF_PASSES];
    uint64_t next;     /* slots handed out */
    uint64_t cb_first; /* first slot of the command buffer being filled */
    uint64_t done;     /* slots resolved by completion handlers (atomic) */
    int64_t open_slot; /* the open draw pass, -1 if none */
    unsigned int dropped;

    /* Totals since the last report, under lock */
    pthread_mutex_t lock;
    unsigned int passes[PASS_KINDS], unsampled;
    double frag[PASS_KINDS], vert[PASS_KINDS];
    ProfShape shapes[PROF_SHAPES];
    unsigned int num_shapes, other_shapes;

    /* GPU ticks to nanoseconds, from two timestamp samples */
    MTLTimestamp cal_cpu, cal_gpu;
    int64_t cal_wall_ns;
    double ns_per_tick;
} GpuProf;

struct MtlBackend {
    struct GpuProf *prof;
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
    id<MTLTexture> late_textures[3];
    unsigned int late_next;
    uint64_t late_seq;     /* Latest late present queued (atomic) */
    unsigned int late_skipped, late_presented; /* atomic */
    /* The last late present, to repeat it (PFIFO thread only) */
    struct {
        id<MTLTexture> frame; /* Retained; nil: nothing to repeat */
        id<MTLCommandBuffer> commands; /* Retained; holds its copy */
        float aspect;
        double region[4];
        bool has_region;
    } late_last;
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
    id<MTLCommandQueue> queue;
    /*
     * Late presents go on their own queue: on the main queue a present
     * waited behind the next frame's draws (~10 ms), missed its refresh,
     * and was replaced by a newer frame (log 98bf6e9a: 4-10/s).
     */
    id<MTLCommandQueue> present_queue;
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

    id<MTLBuffer> ring;
    size_t ring_offset;

    /* With frame ahead: each frame fills its own ring */
    bool frame_ahead;
    id<MTLBuffer> spare_ring;
    id<MTLCommandBuffer> frame_commands; /* End of the previous frame */

    /* Work being encoded, with the open draw pass and its targets */
    id<MTLCommandBuffer> commands;
    id<MTLRenderCommandEncoder> pass;
    id<MTLTexture> pass_color, pass_depth;
    id<MTLRenderPipelineState> pass_pipeline;
    float pass_depth_slope;

    /*
     * Occlusion query slots. The open pass counts into slot pass_query (-1:
     * not counting) for segment pass_segment.
     */
    id<MTLBuffer> visibility;
    /*
     * The slots are a ring. These count slots ever taken, submitted to the
     * GPU, finished by it, and read; finished is also set by completion
     * handlers.
     */
    uint64_t queries_taken, queries_submitted, queries_done, queries_read;
    uint64_t frame_queries; /* Submitted by the end of frame_commands */
    void (*query_done)(void *opaque);
    void *query_opaque;
    uint32_t query_segments[MTL_MAX_QUERIES];
    int pass_query;
    uint32_t pass_segment;

    /* GPU time of finished command buffers, added by completion handlers */
    uint64_t gpu_ns;

    /* Most recently submitted work not yet waited for */
    id<MTLCommandBuffer> last_commands;
    unsigned int command_errors;
};

static int64_t wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static GpuProf *prof_create(id<MTLDevice> device)
{
    const char *gpu = getenv("XEMU_IOS_GPU_PROFILE");
    const char *tcg = getenv("XEMU_IOS_TCG_PROFILE");

    if (!(gpu && gpu[0] == '1') && !(tcg && tcg[0] == '1')) {
        return NULL;
    }
    if (![device supportsCounterSampling:
                     MTLCounterSamplingPointAtStageBoundary]) {
        fprintf(stderr, "xemu_ios: metal: gpu pass profiler: stage "
                "boundary sampling not supported\n");
        return NULL;
    }

    id<MTLCounterSet> timestamps = nil;
    for (id<MTLCounterSet> set in device.counterSets) {
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) {
            timestamps = set;
        }
    }
    if (!timestamps) {
        fprintf(stderr, "xemu_ios: metal: gpu pass profiler: no timestamp "
                "counters\n");
        return NULL;
    }

    MTLCounterSampleBufferDescriptor *desc =
        [[MTLCounterSampleBufferDescriptor alloc] init];
    desc.counterSet = timestamps;
    desc.storageMode = MTLStorageModeShared;
    desc.sampleCount = PROF_PASSES_PER_BUFFER * 4;
    GpuProf *prof = calloc(1, sizeof(*prof));
    for (int i = 0; i < PROF_BUFFERS; i++) {
        NSError *error = nil;
        prof->samples[i] =
            [device newCounterSampleBufferWithDescriptor:desc error:&error];
        if (!prof->samples[i]) {
            fprintf(stderr, "xemu_ios: metal: gpu pass profiler: %s\n",
                    error.localizedDescription.UTF8String);
            for (int j = 0; j < i; j++) {
                [prof->samples[j] release];
            }
            free(prof);
            [desc release];
            return NULL;
        }
    }
    [desc release];

    prof->open_slot = -1;
    pthread_mutex_init(&prof->lock, NULL);
    [device sampleTimestamps:&prof->cal_cpu gpuTimestamp:&prof->cal_gpu];
    prof->cal_wall_ns = wall_ns();
    fprintf(stderr, "xemu_ios: metal: gpu pass profiler on\n");
    return prof;
}

/*
 * Time the render pass about to be made from @desc. Returns its slot, or -1
 * when not profiling or every slot is still waiting for the GPU.
 */
static int64_t prof_begin(MtlBackend *backend, MTLRenderPassDescriptor *desc,
                          int kind)
{
    GpuProf *prof = backend->prof;

    if (!prof) {
        return -1;
    }
    if (prof->next - __atomic_load_n(&prof->done, __ATOMIC_ACQUIRE) >=
        PROF_PASSES) {
        prof->dropped++;
        return -1;
    }

    uint64_t slot = prof->next++;
    ProfPass *p = &prof->pass[slot % PROF_PASSES];
    id<MTLTexture> color = desc.colorAttachments[0].texture;
    id<MTLTexture> depth = desc.depthAttachment.texture;

    memset(p, 0, sizeof(*p));
    p->kind = kind;
    p->has_color = color != nil;
    p->has_depth = depth != nil;
    p->color_load = color &&
        desc.colorAttachments[0].loadAction == MTLLoadActionLoad;
    p->depth_load = depth &&
        desc.depthAttachment.loadAction == MTLLoadActionLoad;
    p->color_format = color ? (uint16_t)color.pixelFormat : 0;
    p->width = color ? color.width : depth ? depth.width : 0;
    p->height = color ? color.height : depth ? depth.height : 0;
    p->depth_width = depth ? depth.width : 0;
    p->depth_height = depth ? depth.height : 0;

    MTLRenderPassSampleBufferAttachmentDescriptor *at =
        desc.sampleBufferAttachments[0];
    unsigned int ring = slot % PROF_PASSES;
    NSUInteger base = (ring % PROF_PASSES_PER_BUFFER) * 4;
    at.sampleBuffer = prof->samples[ring / PROF_PASSES_PER_BUFFER];
    at.startOfVertexSampleIndex = base;
    at.endOfVertexSampleIndex = base + 1;
    at.startOfFragmentSampleIndex = base + 2;
    at.endOfFragmentSampleIndex = base + 3;
    return slot;
}

static bool prof_same_shape(const ProfPass *a, const ProfPass *b)
{
    return a->kind == b->kind && a->has_color == b->has_color &&
           a->has_depth == b->has_depth && a->color_load == b->color_load &&
           a->depth_load == b->depth_load &&
           a->color_format == b->color_format && a->width == b->width &&
           a->height == b->height && a->depth_width == b->depth_width &&
           a->depth_height == b->depth_height;
}

/* Stage time in ticks, or -1 if the GPU took no sample for it */
static double prof_span(const MTLCounterResultTimestamp *t, unsigned int i)
{
    uint64_t start = t[i].timestamp, end = t[i + 1].timestamp;

    if (start == MTLCounterErrorValue || end == MTLCounterErrorValue ||
        !start || end < start) {
        return -1;
    }
    return (double)(end - start);
}

static void prof_add(GpuProf *prof, uint64_t first, uint64_t count)
{
    pthread_mutex_lock(&prof->lock);
    for (uint64_t done = 0; done < count;) {
        uint64_t at = (first + done) % PROF_PASSES;
        uint64_t in_buffer = at % PROF_PASSES_PER_BUFFER;
        uint64_t n = MIN(count - done, PROF_PASSES_PER_BUFFER - in_buffer);
        NSData *data = [prof->samples[at / PROF_PASSES_PER_BUFFER]
            resolveCounterRange:NSMakeRange(in_buffer * 4, n * 4)];
        const MTLCounterResultTimestamp *t = data.bytes;

        for (uint64_t i = 0; t && i < n &&
             (i + 1) * 4 * sizeof(*t) <= data.length; i++) {
            const ProfPass *p = &prof->pass[at + i];
            double vert = prof_span(t, i * 4);
            double frag = prof_span(t, i * 4 + 2);

            prof->passes[p->kind]++;
            if (frag < 0 && vert < 0) {
                prof->unsampled++;
                continue;
            }
            vert = MAX(vert, 0);
            frag = MAX(frag, 0);
            prof->vert[p->kind] += vert;
            prof->frag[p->kind] += frag;

            ProfShape *shape = NULL;
            for (unsigned int k = 0; k < prof->num_shapes; k++) {
                if (prof_same_shape(&prof->shapes[k].shape, p)) {
                    shape = &prof->shapes[k];
                    break;
                }
            }
            if (!shape && prof->num_shapes < PROF_SHAPES) {
                shape = &prof->shapes[prof->num_shapes++];
                shape->shape = *p;
            }
            if (!shape) {
                prof->other_shapes++;
                continue;
            }
            shape->passes++;
            shape->draws += p->draws;
            shape->vert += vert;
            shape->frag += frag;
        }
        done += n;
    }
    pthread_mutex_unlock(&prof->lock);
    __atomic_store_n(&prof->done, first + count, __ATOMIC_RELEASE);
}

/* Before a commit: resolve this buffer's passes when the GPU is done */
static void prof_commit(MtlBackend *backend, id<MTLCommandBuffer> commands)
{
    GpuProf *prof = backend->prof;

    if (!prof || prof->next == prof->cb_first) {
        return;
    }
    uint64_t first = prof->cb_first, count = prof->next - prof->cb_first;
    prof->cb_first = prof->next;
    [commands addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        prof_add(prof, first, count);
    }];
}

static const char *prof_format_name(uint16_t format, char *buf, size_t size)
{
    switch (format) {
    case MTLPixelFormatBGRA8Unorm:
        return "bgra8";
    case MTLPixelFormatB5G6R5Unorm:
        return "565";
    case MTLPixelFormatBGR5A1Unorm:
        return "5551";
    case MTLPixelFormatR32Uint:
        return "r32u";
    case MTLPixelFormatR16Unorm:
        return "r16";
    default:
        snprintf(buf, size, "fmt%u", format);
        return buf;
    }
}

static int prof_shape_cmp(const void *a, const void *b)
{
    const ProfShape *x = a, *y = b;
    double tx = x->frag + x->vert, ty = y->frag + y->vert;
    return tx < ty ? 1 : tx > ty ? -1 : 0;
}

void mtl_backend_gpu_profile_report(MtlBackend *backend, double seconds)
{
    GpuProf *prof = backend->prof;

    if (!prof || seconds <= 0) {
        return;
    }

    /* Recalibrate ticks against the wall clock over the window */
    MTLTimestamp cpu, gpu;
    [backend->device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    int64_t now = wall_ns();
    if (gpu > prof->cal_gpu && now - prof->cal_wall_ns > 500000000) {
        prof->ns_per_tick =
            (double)(now - prof->cal_wall_ns) / (double)(gpu - prof->cal_gpu);
        prof->cal_cpu = cpu;
        prof->cal_gpu = gpu;
        prof->cal_wall_ns = now;
    }
    double ms = prof->ns_per_tick > 0 ? prof->ns_per_tick / 1e6 : 0;

    pthread_mutex_lock(&prof->lock);
    char line[1024];
    int len = snprintf(line, sizeof(line),
                       "xemu_ios: metal: gpu-passes: ns_per_tick=%.3f "
                       "unsampled=%u dropped=%u |",
                       prof->ns_per_tick, prof->unsampled, prof->dropped);
    for (int k = 0; k < PASS_KINDS && len < (int)sizeof(line); k++) {
        if (!prof->passes[k]) {
            continue;
        }
        len += snprintf(line + len, sizeof(line) - len,
                        " %s n=%.1f/s frag=%.1fms vert=%.1fms",
                        pass_kind_names[k], prof->passes[k] / seconds,
                        prof->frag[k] * ms, prof->vert[k] * ms);
    }
    fprintf(stderr, "%s\n", line);

    qsort(prof->shapes, prof->num_shapes, sizeof(prof->shapes[0]),
          prof_shape_cmp);
    len = snprintf(line, sizeof(line), "xemu_ios: metal: gpu-pass shapes:");
    for (unsigned int k = 0; k < prof->num_shapes && k < 8 &&
         len < (int)sizeof(line); k++) {
        const ProfShape *sh = &prof->shapes[k];
        const ProfPass *p = &sh->shape;
        char fmt[16];
        char depth[40] = "";
        if (p->has_depth) {
            snprintf(depth, sizeof(depth), "+z%ux%u%s", p->depth_width,
                     p->depth_height, p->depth_load ? "(load)" : "");
        }
        len += snprintf(line + len, sizeof(line) - len,
                        " | %s %ux%u %s%s%s n=%u draws=%u frag=%.1fms "
                        "vert=%.1fms",
                        pass_kind_names[p->kind], p->width, p->height,
                        p->has_color ?
                            prof_format_name(p->color_format, fmt,
                                             sizeof(fmt)) : "-",
                        p->color_load ? "(load)" : "", depth, sh->passes,
                        sh->draws, sh->frag * ms, sh->vert * ms);
    }
    fprintf(stderr, "%s%s\n", line,
            prof->other_shapes ? " | (more shapes not listed)" : "");

    memset(prof->passes, 0, sizeof(prof->passes));
    memset(prof->frag, 0, sizeof(prof->frag));
    memset(prof->vert, 0, sizeof(prof->vert));
    memset(prof->shapes, 0, sizeof(prof->shapes));
    prof->num_shapes = prof->other_shapes = prof->unsampled = 0;
    prof->dropped = 0;
    pthread_mutex_unlock(&prof->lock);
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
        }
        pthread_mutex_lock(&backend->skin_lock);
        /* Command buffers keep their own references to textures in use */
        [backend->skin_textures[index] release];
        backend->skin_textures[index] = texture;
        pthread_mutex_unlock(&backend->skin_lock);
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

/* Draws the controls over what the encoder has drawn (present passes) */
static void draw_skin(MtlBackend *backend, id<MTLRenderCommandEncoder> encoder,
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
    if (backend->prof) {
        backend->prof->open_slot = -1;
    }
}

/* The command buffer being filled, created on demand. */
static id<MTLCommandBuffer> open_commands(MtlBackend *backend)
{
    if (!backend->commands) {
        backend->commands = [[backend->queue commandBuffer] retain];
    }
    return backend->commands;
}

void mtl_backend_flush(MtlBackend *backend)
{
    @autoreleasepool {
        end_pass(backend);
        if (backend->commands) {
            MtlBackend *owner = backend;
            [backend->commands addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                double start = cb.GPUStartTime, end = cb.GPUEndTime;
                pthread_mutex_lock(&owner->gpu_lock);
                start = MAX(start, owner->gpu_last_end);
                owner->gpu_last_end = MAX(owner->gpu_last_end, end);
                pthread_mutex_unlock(&owner->gpu_lock);
                if (end > start) {
                    __atomic_fetch_add(&owner->gpu_ns,
                                       (uint64_t)((end - start) * 1e9),
                                       __ATOMIC_RELAXED);
                }
            }];
            prof_commit(backend, backend->commands);
            if (backend->queries_taken != backend->queries_submitted) {
                uint64_t upto = backend->queries_taken;
                void (*done)(void *) = backend->query_done;
                void *opaque = backend->query_opaque;
                backend->queries_submitted = upto;
                [backend->commands
                    addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                    queries_finished(owner, upto);
                    if (done) {
                        /*
                         * Not from here: done takes a lock whose holder may
                         * be waiting for this buffer and its handlers.
                         */
                        dispatch_async(dispatch_get_global_queue(
                                           QOS_CLASS_USER_INTERACTIVE, 0),
                                       ^{ done(opaque); });
                    }
                }];
            }
            [backend->commands commit];
            backend->draws_since_submit = 0;
            backend->submits++;
            [backend->last_commands release];
            backend->last_commands = backend->commands;
            backend->commands = nil;
        }
    }
}

void mtl_backend_wait(MtlBackend *backend)
{
    @autoreleasepool {
        mtl_backend_flush(backend);
        if (backend->last_commands) {
            /* Buffers of one queue finish in order, so this covers all */
            wait_for(backend, backend->last_commands);
            [backend->last_commands release];
            backend->last_commands = nil;
        }
        queries_finished(backend, backend->queries_submitted);
        [backend->frame_commands release];
        backend->frame_commands = nil;
        backend->ring_offset = 0;
    }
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

bool mtl_backend_enable_frame_ahead(MtlBackend *backend)
{
    backend->spare_ring =
        [backend->device newBufferWithLength:RING_SIZE
                                     options:MTLResourceStorageModeShared];
    backend->frame_ahead = backend->spare_ring != nil;
    return backend->frame_ahead;
}

void mtl_backend_end_frame(MtlBackend *backend)
{
    @autoreleasepool {
        mtl_backend_flush(backend);
        if (backend->frame_commands) {
            wait_for(backend, backend->frame_commands);
            queries_finished(backend, backend->frame_queries);
            [backend->frame_commands release];
        }
        backend->frame_commands = [backend->last_commands retain];
        backend->frame_queries = backend->queries_submitted;

        /* The other ring was last used by the frame that just finished */
        id<MTLBuffer> ring = backend->ring;
        backend->ring = backend->spare_ring;
        backend->spare_ring = ring;
        backend->ring_offset = 0;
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

    MTLSamplerDescriptor *sampler = [[MTLSamplerDescriptor alloc] init];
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
        backend->drawable_queue = dispatch_queue_create(
            "xemu.metal.drawables",
            dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        backend->layer = [layer retain];
        /* Only ever rendered to: lets the drawable stay compressed */
        layer.framebufferOnly = YES;
        backend->device = MTLCreateSystemDefaultDevice();
        if (!backend->device) {
            *error = "Metal renderer: no Metal device";
            mtl_backend_destroy(backend);
            return NULL;
        }

        backend->queue = [backend->device newCommandQueue];
        backend->present_queue = [backend->device newCommandQueue];
        backend->submit_draws = 256;
        backend->prof = prof_create(backend->device);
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
            backend->skin_pipeline = new_skin_pipeline(backend);
            /* Without it, presents just leave the video out */
            backend->overlay_pipeline = new_pipeline(
                backend, @"display_overlay_fs", MTLPixelFormatBGRA8Unorm,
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

        backend->ring = [backend->device
            newBufferWithLength:RING_SIZE
                        options:MTLResourceStorageModeShared];
        backend->visibility = [backend->device
            newBufferWithLength:MTL_MAX_QUERIES * sizeof(uint64_t)
                        options:MTLResourceStorageModeShared];
        backend->pass_query = -1;
        if (!backend->ring || !backend->visibility ||
            !create_dummy_textures(backend) ||
            !create_depth_fill(backend) || !create_swizzle(backend)) {
            *error = "Metal renderer: could not set up drawing resources";
            mtl_backend_destroy(backend);
            return NULL;
        }

        if (@available(iOS 16.4, macOS 11.0, *)) {
            backend->supports_bc = backend->device.supportsBCTextureCompression;
        }
        backend->supports_border_color =
            [backend->device supportsFamily:MTLGPUFamilyApple7];

        layer.device = backend->device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;

        fprintf(stderr,
                "xemu_ios: metal: device %s, %zu MiB video memory, "
                "bc_textures=%d border_color=%d\n",
                backend->device.name.UTF8String, vram_size >> 20,
                backend->supports_bc, backend->supports_border_color);
        return backend;
    }
}

void mtl_backend_destroy(MtlBackend *backend)
{
    if (!backend) {
        return;
    }

    mtl_backend_wait(backend);
    if (backend->drawable_queue) {
        /* Let a present in progress finish before the layer goes */
        dispatch_sync(backend->drawable_queue, ^{});
        dispatch_release(backend->drawable_queue);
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
    for (int i = 0; i < 3; i++) {
        [backend->late_textures[i] release];
    }
    for (int i = 0; i < MTL_SKIN_MAX_QUADS; i++) {
        [backend->skin_textures[i] release];
    }
    [backend->skin_pipeline release];
    [backend->dummy_sampler release];
    [backend->ring release];
    [backend->spare_ring release];
    [backend->swizzle_scratch release];
    [backend->swizzle_pipeline release];
    [backend->unswizzle_pipeline release];
    [backend->library release];
    [backend->vram release];
    [backend->late_last.frame release];
    [backend->late_last.commands release];
    [backend->queue release];
    [backend->present_queue release];
    [backend->device release];
    [backend->layer release];
    free(backend);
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
            end_pass(backend);
            MTLRenderPassDescriptor *pass =
                [MTLRenderPassDescriptor renderPassDescriptor];
            pass.depthAttachment.texture = texture;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1.0;
            pass.stencilAttachment.texture = texture;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            prof_begin(backend, pass, PASS_DEPTH_INIT);
            [[open_commands(backend)
                renderCommandEncoderWithDescriptor:pass] endEncoding];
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

    /* Command buffers keep their own references to the texture. */
    [image->stencil release];
    [image->texture release];
    free(image);
}

/*
 * A texture of the image's format at its guest size, for scaling through.
 * Commands of one queue run in order, so it can be reused at once.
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
        [texture release];
        texture = [backend->device newTextureWithDescriptor:desc];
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
    MTLRenderPassDescriptor *pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    end_pass(backend);
    id<MTLRenderCommandEncoder> encoder =
        [open_commands(backend) renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:backend->resample_pipelines[format]];
    [encoder setFragmentTexture:src atIndex:0];
    [encoder setFragmentBytes:&params length:sizeof(params) atIndex:0];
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
    MTLRenderPassDescriptor *pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    end_pass(backend);
    id<MTLRenderCommandEncoder> encoder =
        [open_commands(backend) renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:backend->flip_signs_pipeline];
    [encoder setFragmentTexture:src->texture atIndex:0];
    [encoder setFragmentBytes:&params length:sizeof(params) atIndex:0];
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

    end_pass(backend);
    id<MTLBlitCommandEncoder> blit =
        [open_commands(backend) blitCommandEncoder];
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

    end_pass(backend);
    id<MTLBlitCommandEncoder> blit =
        [open_commands(backend) blitCommandEncoder];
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
 * A replaced scratch buffer stays alive while queued commands use it: they
 * retain it, and Metal orders their use of one that is reused.
 */
static bool reserve_scratch(MtlBackend *backend, size_t size)
{
    if (backend->swizzle_scratch.length >= size) {
        return true;
    }

    [backend->swizzle_scratch release];
    backend->swizzle_scratch =
        [backend->device newBufferWithLength:size
                                     options:MTLResourceStorageModePrivate];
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

    end_pass(backend);
    id<MTLComputeCommandEncoder> encoder =
        [open_commands(backend) computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:from offset:0 atIndex:0];
    [encoder setBuffer:to offset:0 atIndex:1];
    [encoder setBytes:&params length:sizeof(params) atIndex:2];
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

        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image->texture;
        pass.colorAttachments[0].loadAction =
            whole ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);

        end_pass(backend);
        prof_begin(backend, pass, whole ? PASS_CLEAR : PASS_FILL);
        id<MTLRenderCommandEncoder> encoder =
            [open_commands(backend) renderCommandEncoderWithDescriptor:pass];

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
            [encoder setFragmentBytes:rgba length:4 * sizeof(float) atIndex:0];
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
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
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

        end_pass(backend);
        prof_begin(backend, pass, PASS_DEPTH_CLEAR);
        [[open_commands(backend) renderCommandEncoderWithDescriptor:pass]
            endEncoding];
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
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = image->texture;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = image->texture;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;

        end_pass(backend);
        prof_begin(backend, pass, PASS_DEPTH_CLEAR);
        id<MTLRenderCommandEncoder> encoder =
            [open_commands(backend) renderCommandEncoderWithDescriptor:pass];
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
        [encoder setVertexBytes:&depth length:sizeof(depth) atIndex:0];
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

    [pipeline->state release];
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

    [state->state release];
    free(state);
}

static size_t ring_round(size_t size)
{
    return (size + RING_ALIGN - 1) & ~(size_t)(RING_ALIGN - 1);
}

bool mtl_ring_reserve(MtlBackend *backend, size_t size, unsigned int pieces)
{
    size_t needed = size + (size_t)pieces * RING_ALIGN;

    if (needed > RING_SIZE) {
        return false;
    }
    if (backend->ring_offset + needed > RING_SIZE) {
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

    MTLRenderPassDescriptor *desc =
        [MTLRenderPassDescriptor renderPassDescriptor];
    /*
     * Every draw pass can count samples. Each segment gets a fresh, zeroed
     * slot per pass, so the slots must keep their values between passes.
     */
    desc.visibilityResultBuffer = backend->visibility;
    if (@available(iOS 26.0, macOS 26.0, *)) {
        desc.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    }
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
            image->pending_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
        desc.stencilAttachment.clearStencil = image->pending_stencil_value;
        desc.stencilAttachment.storeAction = MTLStoreActionStore;
        image->pending_depth = image->pending_stencil = false;
    }

    int64_t slot = prof_begin(backend, desc, PASS_DRAW);
    id<MTLRenderCommandEncoder> pass =
        [open_commands(backend) renderCommandEncoderWithDescriptor:desc];
    if (!pass) {
        return false;
    }
    if (backend->prof) {
        backend->prof->open_slot = slot;
    }
    backend->pass = [pass retain];
    backend->pass_color = [color retain];
    backend->pass_depth = [depth retain];
    backend->pass_depth_slope = 0.0f;
    /* Hardware clamps depth instead of clipping */
    [pass setDepthClipMode:MTLDepthClipModeClamp];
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
    @autoreleasepool {
        if (!begin_pass(backend, draw)) {
            return;
        }
        id<MTLRenderCommandEncoder> pass = backend->pass;
        if (backend->prof && backend->prof->open_slot >= 0) {
            backend->prof->pass[backend->prof->open_slot % PROF_PASSES]
                .draws++;
        }

        if (backend->pass_pipeline != draw->pipeline->state) {
            backend->pass_pipeline = draw->pipeline->state;
            [pass setRenderPipelineState:backend->pass_pipeline];
        }
        if (draw->depth) {
            [pass setDepthStencilState:draw->depth_state->state];
            [pass setStencilReferenceValue:draw->stencil_ref];
            if (backend->pass_depth_slope != draw->depth_slope) {
                backend->pass_depth_slope = draw->depth_slope;
                [pass setDepthBias:0.0f
                        slopeScale:draw->depth_slope
                             clamp:0.0f];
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
        [pass setViewport:viewport];
        MTLScissorRect scissor = {
            scaled(draw->scissor_x, s), scaled(draw->scissor_y, s),
            scaled(draw->scissor_x + draw->scissor_width, s) -
                scaled(draw->scissor_x, s),
            scaled(draw->scissor_y + draw->scissor_height, s) -
                scaled(draw->scissor_y, s),
        };
        [pass setScissorRect:scissor];
        [pass setCullMode:draw->cull == 1 ? MTLCullModeFront :
                          draw->cull == 2 ? MTLCullModeBack :
                                            MTLCullModeNone];
        [pass setFrontFacingWinding:draw->front_ccw ?
                                        MTLWindingCounterClockwise :
                                        MTLWindingClockwise];
        [pass setTriangleFillMode:draw->wireframe ? MTLTriangleFillModeLines :
                                                    MTLTriangleFillModeFill];
        [pass setBlendColorRed:draw->blend_color[0]
                         green:draw->blend_color[1]
                          blue:draw->blend_color[2]
                         alpha:draw->blend_color[3]];

        for (unsigned int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
            if (draw->attributes & (1u << i)) {
                [pass setVertexBuffer:backend->ring
                               offset:draw->attribute_offsets[i]
                              atIndex:i];
            }
        }
        if (draw->has_vertex_uniforms) {
            [pass setVertexBuffer:backend->ring
                           offset:draw->vertex_uniforms
                          atIndex:MTL_VERTEX_UNIFORM_INDEX];
        }
        if (draw->has_fragment_uniforms) {
            [pass setFragmentBuffer:backend->ring
                             offset:draw->fragment_uniforms
                            atIndex:MTL_FRAGMENT_UNIFORM_INDEX];
        }
        for (unsigned int i = 0; i < MTL_NUM_TEXTURE_SLOTS; i++) {
            unsigned int kind = draw->samplers[i];
            if (kind != MTL_SAMPLER_NONE && kind <= MTL_SAMPLER_CUBE) {
                bool real = draw->textures[i] && draw->texture_samplers[i];
                [pass setFragmentTexture:real ? draw->textures[i]->texture :
                                                backend->dummy_textures[kind]
                                 atIndex:MTL_FIRST_TEXTURE_INDEX + i];
                [pass setFragmentSamplerState:
                          real ? draw->texture_samplers[i]->state :
                                 backend->dummy_sampler
                                      atIndex:MTL_FIRST_TEXTURE_INDEX + i];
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
                            indexBuffer:backend->ring
                      indexBufferOffset:draw->index_offset];
        } else {
            [pass drawPrimitives:type
                     vertexStart:draw->vertex_start
                     vertexCount:draw->vertex_count];
        }
        count_draw(backend);
    }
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

    /* Command buffers keep their own references to the texture. */
    [texture->texture release];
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

        end_pass(backend);
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = dst->texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;

        prof_begin(backend, pass, PASS_PACK);
        id<MTLRenderCommandEncoder> encoder =
            [open_commands(backend) renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:*pipeline];
        [encoder setFragmentTexture:depth->texture atIndex:0];
        [encoder setFragmentTexture:depth->stencil atIndex:1];
        struct {
            uint32_t is_float;
            float w_scale;
        } encoding = { float_depth, w_scale };
        [encoder setFragmentBytes:&encoding length:sizeof(encoding) atIndex:0];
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
        end_pass(backend);
        id<MTLBlitCommandEncoder> blit =
            [open_commands(backend) blitCommandEncoder];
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
        end_pass(backend);
        id<MTLBlitCommandEncoder> blit =
            [open_commands(backend) blitCommandEncoder];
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
        return sampler;
    }
}

void mtl_sampler_destroy(MtlSampler *sampler)
{
    if (!sampler) {
        return;
    }

    [sampler->state release];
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
    [backend->fxaa_pipeline release];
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
        [frame release];
        frame = [backend->device newTextureWithDescriptor:desc];
        *texture = frame;
    }
    return frame;
}

static void encode_fxaa(MtlBackend *backend, id<MTLCommandBuffer> commands,
                        id<MTLTexture> dst, id<MTLTexture> source)
{
    MTLRenderPassDescriptor *pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    prof_begin(backend, pass, PASS_PRESENT);
    id<MTLRenderCommandEncoder> encoder =
        [commands renderCommandEncoderWithDescriptor:pass];
    /* dst may lack an edge at the left and the top (frame_texture) */
    [encoder setViewport:(MTLViewport){ (double)dst.width - source.width,
                                        (double)dst.height - source.height,
                                        source.width, source.height, 0.0,
                                        1.0 }];
    [encoder setRenderPipelineState:backend->fxaa_pipeline];
    [encoder setFragmentTexture:source atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                vertexStart:0
                vertexCount:3];
    [encoder endEncoding];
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

        id<MTLTexture> target = drawable.texture;
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        end_pass(backend);
        id<MTLCommandBuffer> commands = open_commands(backend);

        /* Video frames are left alone: the overlay keys on their pixels */
        id<MTLTexture> smoothed = nil;
        if (image && backend->fxaa_pipeline &&
            !(overlay && overlay->video)) {
            smoothed =
                frame_texture(backend, &backend->fxaa_texture, image->texture,
                              mtl_uncovered_edge(image->half_scale));
            if (smoothed) {
                encode_fxaa(backend, commands, smoothed, image->texture);
            }
        }

        prof_begin(backend, pass, PASS_PRESENT);
        id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:pass];

        if (image) {
            bool with_video =
                overlay && overlay->video && backend->overlay_pipeline;
            /* Still to be left out: not with video, placed in the frame */
            unsigned int edge = !with_video && !smoothed ?
                                    mtl_uncovered_edge(image->half_scale) :
                                    0;
            MTLViewport viewport =
                fit_viewport(target.width, target.height, aspect, region);
            if (edge) {
                [encoder setScissorRect:hide_edge(&viewport, target,
                                                  image->texture, edge)];
            }
            [encoder setViewport:viewport];
            if (with_video) {
                OverlayParams params = {
                    .in_pos = { overlay->in_pos[0], overlay->in_pos[1] },
                    .out_pos = { overlay->out_pos[0], overlay->out_pos[1] },
                    .out_size = { overlay->out_size[0], overlay->out_size[1] },
                    .scale = { overlay->scale[0], overlay->scale[1] },
                    .key = { overlay->key[0], overlay->key[1],
                             overlay->key[2], 0 },
                    .key_levels = { overlay->key_levels[0],
                                    overlay->key_levels[1],
                                    overlay->key_levels[2], 0 },
                    .color_key = overlay->color_key,
                    .frame_scale = image->half_scale / 2.0f,
                };
                [encoder setRenderPipelineState:backend->overlay_pipeline];
                [encoder setFragmentTexture:overlay->video->texture atIndex:1];
                [encoder setFragmentBytes:&params
                                   length:sizeof(params)
                                  atIndex:0];
            } else {
                [encoder setRenderPipelineState:backend->display_pipeline];
            }
            [encoder setFragmentTexture:smoothed ? smoothed : image->texture
                                atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
            if (edge) {
                [encoder setScissorRect:(MTLScissorRect){ 0, 0, target.width,
                                                          target.height }];
            }
        }
        draw_skin(backend, encoder, target.width, target.height);

        [encoder endEncoding];
        /*
         * presentedTime is 0 when the drawable never reached the screen.
         * The backend lives until the app exits, so the handler may use it.
         */
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            note_presented(backend, shown.presentedTime);
        }];
        [commands presentDrawable:drawable];
        [drawable release];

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

static void count_gpu_time(MtlBackend *owner, id<MTLCommandBuffer> cb)
{
    double start = cb.GPUStartTime, end = cb.GPUEndTime;
    pthread_mutex_lock(&owner->gpu_lock);
    start = MAX(start, owner->gpu_last_end);
    owner->gpu_last_end = MAX(owner->gpu_last_end, end);
    pthread_mutex_unlock(&owner->gpu_lock);
    if (end > start) {
        __atomic_fetch_add(&owner->gpu_ns, (uint64_t)((end - start) * 1e9),
                           __ATOMIC_RELAXED);
    }
}

/* On drawable_queue, once the frame's copy has finished on the GPU */
static void late_present_now(MtlBackend *backend, id<MTLTexture> frame,
                             float aspect, const double *region,
                             uint64_t seq, bool repeat)
{
    @autoreleasepool {
        /* A newer frame is on its way: show that one instead */
        if (__atomic_load_n(&backend->late_seq, __ATOMIC_RELAXED) != seq) {
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }

        double flip = repeat ? 0.0 : xemu_ios_frame_lock_take_flip();
        /* The frame is ready: before the wait was over if there was one */
        xemu_ios_frame_lock_ready(flip, xemu_ios_frame_lock_wait(flip));
        if (xemu_ios_frame_lock_leave_out(flip)) {
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }

        pthread_mutex_lock(&backend->drawable_lock);
        CAMetalLayer *layer = [backend->layer retain];
        pthread_mutex_unlock(&backend->drawable_lock);
        /* May wait for iOS to hand one back: this queue, not the GPU thread */
        CFTimeInterval wait_start = CACurrentMediaTime();
        id<CAMetalDrawable> drawable = layer ? [layer nextDrawable] : nil;
        CFTimeInterval waited = CACurrentMediaTime() - wait_start;
        [layer release];
        if (!drawable) {
            __atomic_fetch_add(&backend->late_skipped, 1, __ATOMIC_RELAXED);
            return;
        }
        xemu_ios_frame_lock_drawable(flip, (int64_t)(waited * 1e6));

        id<MTLTexture> target = drawable.texture;
        MTLRenderPassDescriptor *pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        /* The frame copy is complete (this runs after its command buffer) */
        id<MTLCommandQueue> queue =
            backend->present_queue ? backend->present_queue : backend->queue;
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:pass];
        if (frame) {
            [encoder setViewport:fit_viewport(target.width, target.height,
                                              aspect, region)];
            [encoder setRenderPipelineState:backend->display_pipeline];
            [encoder setFragmentTexture:frame atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:3];
        }
        draw_skin(backend, encoder, target.width, target.height);
        [encoder endEncoding];

        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            note_presented(backend, shown.presentedTime);
            xemu_ios_frame_lock_shown(flip, commands.GPUEndTime,
                                      shown.presentedTime, repeat);
        }];
        [commands presentDrawable:drawable];
        MtlBackend *owner = backend;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            count_gpu_time(owner, cb);
        }];
        [commands commit];
        __atomic_fetch_add(&backend->late_presented, 1, __ATOMIC_RELAXED);
    }
}

static void late_forget(MtlBackend *backend)
{
    [backend->late_last.frame release];
    [backend->late_last.commands release];
    backend->late_last.frame = nil;
    backend->late_last.commands = nil;
}

bool mtl_backend_present_late(MtlBackend *backend, MtlImage *image,
                              float aspect, const double *region,
                              bool *wait_for_gpu)
{
    *wait_for_gpu = false;
    late_forget(backend);

    @autoreleasepool {
        id<MTLTexture> frame = nil;
        end_pass(backend);
        id<MTLCommandBuffer> commands = open_commands(backend);

        if (image) {
            id<MTLTexture> source = image->texture;
            unsigned int slot = backend->late_next;
            backend->late_next = (slot + 1) % 3;
            unsigned int edge = mtl_uncovered_edge(image->half_scale);
            id<MTLTexture> copy = frame_texture(
                backend, &backend->late_textures[slot], source, edge);
            if (!copy) {
                return false;
            }
            /* Ordered after the frame's draws, before anything later */
            if (backend->fxaa_pipeline) {
                encode_fxaa(backend, commands, copy, source);
            } else {
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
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
            frame = [copy retain];
        }

        uint64_t seq = __atomic_add_fetch(&backend->late_seq, 1,
                                          __ATOMIC_RELAXED);
        /* Blocks cannot capture arrays: a struct copy */
        struct { double v[4]; } area = { { 0, 0, 0, 0 } };
        bool has_region = region && region[2] > 0.0 && region[3] > 0.0;
        if (has_region) {
            memcpy(area.v, region, sizeof(area.v));
        }
        if (frame) {
            backend->late_last.frame = [frame retain];
            backend->late_last.commands = [commands retain];
            backend->late_last.aspect = aspect;
            backend->late_last.has_region = has_region;
            memcpy(backend->late_last.region, area.v, sizeof(area.v));
        }
        MtlBackend *owner = backend;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            dispatch_async(owner->drawable_queue, ^{
                late_present_now(owner, frame, aspect,
                                 has_region ? area.v : NULL, seq, false);
                [frame release];
            });
        }];

        /* The CPU still waits for the GPU as before (caller), unless ahead */
        mtl_backend_flush(backend);
        *wait_for_gpu = !backend->frame_ahead;
        return true;
    }
}

bool mtl_backend_present_late_again(MtlBackend *backend)
{
    id<MTLTexture> frame = backend->late_last.frame;

    if (!frame) {
        return false;
    }
    if (backend->late_last.commands.status < MTLCommandBufferStatusCompleted) {
        /* Its first present is still to come, and draws the new controls */
        return true;
    }

    uint64_t seq = __atomic_add_fetch(&backend->late_seq, 1, __ATOMIC_RELAXED);
    float aspect = backend->late_last.aspect;
    bool has_region = backend->late_last.has_region;
    struct { double v[4]; } area;
    memcpy(area.v, backend->late_last.region, sizeof(area.v));
    [frame retain];
    dispatch_async(backend->drawable_queue, ^{
        late_present_now(backend, frame, aspect, has_region ? area.v : NULL,
                         seq, true);
        [frame release];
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
