/*
 * Geforce NV2A PGRAPH vertex shaders as Metal Shading Language
 *
 * vsh.c, vsh-prog.c and vsh-ff.c write their code once. These definitions
 * give the GLSL names they use a meaning in MSL.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_GLSL_VSH_MSL_H
#define HW_XBOX_NV2A_PGRAPH_GLSL_VSH_MSL_H

/* Comes first in the shader */
static const char vsh_msl_preamble[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "using vec2 = float2;\n"
    "using vec3 = float3;\n"
    "using vec4 = float4;\n"
    "using mat4 = float4x4;\n"
    /* GLSL converts the bounds to the type of the value; MSL does not */
    "template<typename T, typename L, typename H>\n"
    "inline T vsh_clamp(T x, L lo, H hi) { return clamp(x, T(lo), T(hi)); }\n"
    "template<typename T, typename Y>\n"
    "inline T vsh_max(T x, Y y) { return max(x, T(y)); }\n"
    "inline float uintBitsToFloat(uint u) { return as_type<float>(u); }\n"
    "inline uint floatBitsToUint(float f) { return as_type<uint>(f); }\n"
    "inline bool4 lessThan(float4 a, float4 b) { return a < b; }\n"
    "inline bool4 greaterThanEqual(float4 a, float4 b) { return a >= b; }\n"
    "inline float4 mix(float4 a, float4 b, bool4 s) "
    "{ return select(a, b, s); }\n"
    "#define inversesqrt rsqrt\n"
    "#define bitfieldExtract(v, offset, bits) "
    "extract_bits(v, uint(offset), uint(bits))\n"
    "#define precise\n"
    /* The shared code defines it again */
    "#undef INFINITY\n"
    "#define clamp vsh_clamp\n"
    "#define max vsh_max\n";

#endif
