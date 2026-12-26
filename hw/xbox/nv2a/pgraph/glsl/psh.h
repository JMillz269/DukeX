/*
 * Geforce NV2A PGRAPH GLSL Shader Generator
 *
 * Copyright (c) 2013 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2020-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_GLSL_PSH_H
#define HW_XBOX_NV2A_PGRAPH_GLSL_PSH_H

#include "common.h"
#include "hw/xbox/nv2a/nv2a_regs.h"
#include "hw/xbox/nv2a/pgraph/psh_regs.h"

typedef struct PGRAPHState PGRAPHState;

enum PshDepthFormat {
    DEPTH_FORMAT_D24,
    DEPTH_FORMAT_D16,
    DEPTH_FORMAT_F24,
    DEPTH_FORMAT_F16,
};

enum PshTexEncoding {
    TEX_ENCODING_DEFAULT,
    /* X8_Y24 depth stored as a packed integer (Vulkan only). */
    TEX_ENCODING_X8Y24,
    /* YB16YA16 stored as R16G16 (R = YA, G = YB). */
    TEX_ENCODING_YB16YA16,
};

typedef struct PshState {
    uint32_t combiner_control;
    uint32_t shader_stage_program;
    uint32_t other_stage_input;
    uint32_t final_inputs_0;
    uint32_t final_inputs_1;

    uint32_t rgb_inputs[8], rgb_outputs[8];
    uint32_t alpha_inputs[8], alpha_outputs[8];

    bool point_sprite;
    bool light_two_side;
    bool rect_tex[4];
    bool snorm_tex[4];
    uint8_t offset_tex[4]; /* Channels stored as value + 128: see PGRAPHState */
    uint8_t signed_tex[4]; /* Those of them that are read as signed */
    /*
     * Sampled twice, with a transparent black and with an opaque white border,
     * to get any border color: see PGRAPHState
     */
    bool blend_border[4];
    bool guest_texels; /* Do not sample between them: see at_guest_pixel() */
    bool compare_mode[4][4];
    bool alphakill[4];
    int colorkey_mode[4];
    enum ConvolutionFilter conv_tex[4];
    enum PshTexEncoding tex_encoding[4];
    int dim_tex[4];
    bool tex_cubemap[4];

    float border_logical_size[4][3];
    float border_inv_real_size[4][3];

    bool shadow_map[4];
    bool shadow_linear[4]; /* Shadow map with linear filtering */
    enum PshShadowDepthFunc shadow_depth_func;

    bool alpha_test;
    enum PshAlphaFunc alpha_func;

    bool depth_test;
    bool depth_write;
    bool blend;

    bool no_window_clip; /* The renderer takes care of it */
    bool window_clip_exclusive;

    bool smooth_shading;
    bool depth_clipping;
    bool z_perspective;

    unsigned int surface_zeta_format;
    enum PshDepthFormat depth_format;
} PshState;

void pgraph_glsl_set_psh_state(PGRAPHState *pg, PshState *state);

/* The signed channels (bits 0-3: RGBA) in a TEXFILTER register */
static inline uint8_t pgraph_glsl_signed_channels(uint32_t filter)
{
    return (filter & NV_PGRAPH_TEXFILTER0_RSIGNED ? 1 : 0) |
           (filter & NV_PGRAPH_TEXFILTER0_GSIGNED ? 2 : 0) |
           (filter & NV_PGRAPH_TEXFILTER0_BSIGNED ? 4 : 0) |
           (filter & NV_PGRAPH_TEXFILTER0_ASIGNED ? 8 : 0);
}

#define PSH_UNIFORM_DECL_X(S, DECL) \
    DECL(S, alphaRef, int, 1)       \
    DECL(S, borderColor, vec4, 4)   \
    DECL(S, bumpMat, mat2, 4)       \
    DECL(S, bumpOffset, float, 4)   \
    DECL(S, bumpScale, float, 4)    \
    DECL(S, clipRange, vec4, 1)     \
    DECL(S, clipRegion, ivec4, 8)   \
    DECL(S, colorKey, uint, 4)      \
    DECL(S, colorKeyMask, uint, 4)  \
    DECL(S, consts, vec4, 18)       \
    DECL(S, depthFactor, float, 1)  \
    DECL(S, depthOffset, float, 1)  \
    DECL(S, fogColor, vec4, 1)      \
    DECL(S, surfaceScale, vec2, 1) \
    DECL(S, texScale, float, 4)

DECL_UNIFORM_TYPES(PshUniform, PSH_UNIFORM_DECL_X)

typedef struct GenPshGlslOptions {
    bool vulkan;
    bool use_host_depth_interpolation;
    bool use_host_depth_for_perspective;
    bool use_host_depth_with_guest_offset;
    /* Filter linear shadow map lookups as the hardware does (2x2 PCF) */
    bool shadow_pcf;
    int ubo_binding;
    /* The second sampler of a stage with blend_border: 4 after its first */
    int tex_binding;
    /*
     * Write Metal Shading Language, with the entry point "main0", in place of
     * GLSL. Needs vulkan. Buffers, textures and samplers are numbered as the
     * bindings are.
     */
    bool msl;
    /* With msl: receives the GLSL sampler type of each stage, or NULL */
    const char **msl_sampler_types;
} GenPshGlslOptions;

/* Returns NULL if msl is asked for and the shader cannot be written in it */
MString *pgraph_glsl_gen_psh(const PshState *state, GenPshGlslOptions opts);

/* Whether the uniform borderColor is there: only if the shader uses it */
bool pgraph_glsl_psh_has_border_color(const PshState *state);

/* A stage's border color, in the form its texture is sampled in */
void pgraph_glsl_get_border_color(PGRAPHState *pg, int i, float rgba[4]);

void pgraph_glsl_set_psh_uniform_values(PGRAPHState *pg,
                                        const PshUniformLocs locs,
                                        PshUniformValues *values);

#endif
