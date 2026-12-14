/*
 * Geforce NV2A PGRAPH Metal Renderer: shaders written as MSL
 *
 * Separate from translate.h, which backend.m includes without QEMU headers.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_TRANSLATE_MSL_H
#define HW_XBOX_NV2A_PGRAPH_MTL_TRANSLATE_MSL_H

#include "hw/xbox/nv2a/pgraph/glsl/psh.h"
#include "hw/xbox/nv2a/pgraph/glsl/vsh.h"
#include "translate.h"

/*
 * Write a pixel shader as Metal Shading Language directly, without glslang or
 * SPIRV-Cross, and describe its uniform block and textures as the translation
 * would. opts are those for the GLSL. Returns NULL if the shader cannot be
 * written this way. Free with g_free().
 */
char *pgraph_mtl_gen_psh_msl(const PshState *state, GenPshGlslOptions opts,
                             MtlShaderLayout *layout);

/* The same for a vertex shader, which can always be written this way */
char *pgraph_mtl_gen_vsh_msl(const VshState *state, GenVshGlslOptions opts,
                             MtlShaderLayout *layout);

#endif
