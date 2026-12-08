/*
 * Geforce NV2A PGRAPH Metal Renderer: Metal backend
 *
 * Plain C interface, so the Objective-C side needs no QEMU headers.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_BACKEND_H
#define HW_XBOX_NV2A_PGRAPH_MTL_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MtlBackend MtlBackend;
typedef struct MtlImage MtlImage;
typedef struct MtlShader MtlShader;
typedef struct MtlPipeline MtlPipeline;
typedef struct MtlDepthState MtlDepthState;

typedef enum MtlImageFormat {
    MTL_IMAGE_BGRA8,
    MTL_IMAGE_B5G6R5,
    MTL_IMAGE_BGR5A1,
    MTL_IMAGE_FORMAT_COUNT,
    MTL_IMAGE_DEPTH_STENCIL = MTL_IMAGE_FORMAT_COUNT, /* Never loaded/stored */
} MtlImageFormat;

/* Channel bits for mtl_image_clear */
#define MTL_CHANNEL_R 1
#define MTL_CHANNEL_G 2
#define MTL_CHANNEL_B 4
#define MTL_CHANNEL_A 8
#define MTL_CHANNEL_ALL 15

/*
 * Guest video memory is wrapped, not copied: the GPU reads and writes it in
 * place. It must be page aligned. Returns NULL and sets *error to a static
 * message on failure.
 */
MtlBackend *mtl_backend_create(void *metal_layer, void *vram, size_t vram_size,
                               const char **error);
void mtl_backend_destroy(MtlBackend *backend);

MtlImage *mtl_image_create(MtlBackend *backend, MtlImageFormat format,
                           unsigned int width, unsigned int height);
void mtl_image_destroy(MtlImage *image);

/*
 * Copy between video memory and an image. Both return only once the GPU has
 * finished, so video memory is never touched by the GPU behind the caller.
 */
void mtl_image_load(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                    size_t pitch);
void mtl_image_store(MtlBackend *backend, MtlImage *image, size_t vram_offset,
                     size_t pitch);

/* Queued; the rectangle must lie within the image. */
void mtl_image_clear(MtlBackend *backend, MtlImage *image, unsigned int x,
                     unsigned int y, unsigned int width, unsigned int height,
                     const float rgba[4], unsigned int channels);

/* Block until all queued work has finished. */
void mtl_backend_wait(MtlBackend *backend);

/*
 * Compile MSL with entry point "main0". Returns NULL and fills in error on
 * failure.
 */
MtlShader *mtl_shader_create(MtlBackend *backend, const char *msl, char *error,
                             size_t error_size);
void mtl_shader_destroy(MtlShader *shader);

/* Which parts of a depth/stencil image to clear; queued */
void mtl_image_clear_depth(MtlBackend *backend, MtlImage *image,
                           unsigned int x, unsigned int y, unsigned int width,
                           unsigned int height, bool clear_depth, float depth,
                           bool clear_stencil, unsigned int stencil);

#define MTL_NUM_ATTRIBUTES 16
#define MTL_NUM_TEXTURE_SLOTS 4
#define MTL_VERTEX_UNIFORM_INDEX 16
#define MTL_FRAGMENT_UNIFORM_INDEX 0
#define MTL_FIRST_TEXTURE_INDEX 1
#define MTL_NO_COLOR (-1)

typedef enum MtlVertexKind {
    MTL_VERTEX_NONE,
    MTL_VERTEX_UBYTE_NORM,
    MTL_VERTEX_SHORT_NORM,
    MTL_VERTEX_SHORT,
    MTL_VERTEX_FLOAT,
    MTL_VERTEX_INT,
} MtlVertexKind;

/* Compared and hashed as bytes: zero it before filling it in. */
typedef struct MtlPipelineDesc {
    MtlShader *vertex;
    MtlShader *fragment;
    int32_t color_format; /* MtlImageFormat or MTL_NO_COLOR */
    uint8_t has_depth;
    uint8_t color_write; /* MTL_CHANNEL_* */
    uint8_t blend;
    /* Hardware encodings, as in the PGRAPH registers */
    uint8_t blend_sfactor, blend_dfactor, blend_equation;
    struct {
        uint8_t kind; /* MtlVertexKind */
        uint8_t count;
        uint16_t stride; /* A multiple of 4 */
    } attributes[MTL_NUM_ATTRIBUTES];
} MtlPipelineDesc;

/* Compared and hashed as bytes: zero it before filling it in. */
typedef struct MtlDepthDesc {
    uint8_t depth_test, depth_write, depth_func;
    uint8_t stencil_test, stencil_func, read_mask, write_mask;
    uint8_t op_fail, op_zfail, op_zpass;
} MtlDepthDesc;

MtlPipeline *mtl_pipeline_create(MtlBackend *backend,
                                 const MtlPipelineDesc *desc, char *error,
                                 size_t error_size);
void mtl_pipeline_destroy(MtlPipeline *pipeline);
MtlDepthState *mtl_depth_state_create(MtlBackend *backend,
                                      const MtlDepthDesc *desc);
void mtl_depth_state_destroy(MtlDepthState *state);

/*
 * Per-draw data lives in a ring that is reused once the GPU is done with it.
 * Reserve room for everything a draw needs first (this may wait for the GPU),
 * then allocate. Nothing that waits may run between the two.
 */
bool mtl_ring_reserve(MtlBackend *backend, size_t size, unsigned int pieces);
void *mtl_ring_alloc(MtlBackend *backend, size_t size, size_t *offset);

typedef enum MtlPrimitive {
    MTL_PRIM_POINTS,
    MTL_PRIM_LINES,
    MTL_PRIM_TRIANGLES,
} MtlPrimitive;

typedef struct MtlDraw {
    MtlImage *color; /* Either may be NULL, but not both */
    MtlImage *depth;
    MtlPipeline *pipeline;
    MtlDepthState *depth_state;
    unsigned int viewport_width, viewport_height;
    unsigned int scissor_x, scissor_y, scissor_width, scissor_height;
    unsigned int cull; /* 0 none, 1 front, 2 back */
    bool front_ccw;
    bool wireframe;
    float blend_color[4];
    unsigned int stencil_ref;

    /* Ring offsets */
    uint16_t attributes; /* Which vertex buffers are set */
    size_t attribute_offsets[MTL_NUM_ATTRIBUTES];
    bool has_vertex_uniforms, has_fragment_uniforms;
    size_t vertex_uniforms, fragment_uniforms;
    uint8_t samplers[MTL_NUM_TEXTURE_SLOTS]; /* MtlSamplerKind */

    MtlPrimitive primitive;
    unsigned int index_count; /* Zero to draw consecutive vertices */
    size_t index_offset;      /* 32-bit indices */
    unsigned int vertex_start, vertex_count;
} MtlDraw;

/* Queued. Draws to the same targets share a render pass. */
void mtl_draw(MtlBackend *backend, const MtlDraw *draw);

/* Hand queued work to the GPU without waiting for it. */
void mtl_backend_flush(MtlBackend *backend);

/*
 * Show an image (or black, if NULL) at the given aspect ratio. A small square
 * of the indicator brightness marks that the Metal renderer is running.
 */
bool mtl_backend_present(MtlBackend *backend, MtlImage *image, float aspect,
                         float indicator);

#endif
