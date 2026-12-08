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

typedef enum MtlImageFormat {
    MTL_IMAGE_BGRA8,
    MTL_IMAGE_B5G6R5,
    MTL_IMAGE_BGR5A1,
    MTL_IMAGE_FORMAT_COUNT,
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

/*
 * Check that two shaders form a pipeline, given which vertex attributes are
 * read from buffers, as float or as integer data.
 */
bool mtl_shader_link_check(MtlBackend *backend, MtlShader *vertex,
                           MtlShader *fragment, unsigned int float_attrs,
                           unsigned int int_attrs, char *error,
                           size_t error_size);

/*
 * Show an image (or black, if NULL) at the given aspect ratio. A small square
 * of the indicator brightness marks that the Metal renderer is running.
 */
bool mtl_backend_present(MtlBackend *backend, MtlImage *image, float aspect,
                         float indicator);

#endif
