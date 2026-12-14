/*
 * Geforce NV2A PGRAPH Metal Renderer: shader translation
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_TRANSLATE_H
#define HW_XBOX_NV2A_PGRAPH_MTL_TRANSLATE_H

#include <stdbool.h>
#include <stdint.h>

#include "hw/xbox/nv2a/pgraph/glsl/psh.h"

void pgraph_mtl_translate_init(void);
void pgraph_mtl_translate_finalize(void);

/* Where one uniform lives within the uniform block */
typedef struct MtlUniform {
    char name[32];
    uint32_t offset;
    uint32_t components; /* 32-bit values per vector */
    uint32_t vectors;    /* Array elements times matrix columns */
    uint32_t stride;     /* Bytes from one vector to the next */
} MtlUniform;

typedef enum MtlSamplerKind {
    MTL_SAMPLER_NONE,
    MTL_SAMPLER_2D,
    MTL_SAMPLER_2D_UINT,
    MTL_SAMPLER_3D,
    MTL_SAMPLER_CUBE,
} MtlSamplerKind;

#define MTL_MAX_UNIFORMS 32
#define MTL_NUM_TEXTURES 4

typedef struct MtlShaderLayout {
    uint32_t uniform_size; /* Zero if there is no uniform block */
    uint32_t num_uniforms;
    MtlUniform uniforms[MTL_MAX_UNIFORMS];
    uint8_t samplers[MTL_NUM_TEXTURES]; /* MtlSamplerKind */
} MtlShaderLayout;

/*
 * Translate Vulkan-flavored GLSL to Metal Shading Language, whose entry point
 * is "main0". Buffer and texture indices match the GLSL bindings. Textures are
 * expected at bindings tex_binding onwards. Returns NULL and sets *error on
 * failure. Free both strings with g_free().
 */
char *pgraph_mtl_translate_glsl(bool fragment, const char *glsl,
                                int tex_binding, MtlShaderLayout *layout,
                                char **error);

/*
 * Write a pixel shader as Metal Shading Language directly, without glslang or
 * SPIRV-Cross, and describe its uniform block and textures as the translation
 * would. opts are those for the GLSL. Returns NULL if the shader cannot be
 * written this way. Free with g_free().
 */
char *pgraph_mtl_gen_psh_msl(const PshState *state, GenPshGlslOptions opts,
                             MtlShaderLayout *layout);

#endif
