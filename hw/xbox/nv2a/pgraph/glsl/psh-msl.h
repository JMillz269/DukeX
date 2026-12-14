/*
 * Geforce NV2A PGRAPH pixel shaders as Metal Shading Language
 *
 * psh.c writes its combiner code once. These definitions give the GLSL names
 * it uses a meaning in MSL.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_GLSL_PSH_MSL_H
#define HW_XBOX_NV2A_PGRAPH_GLSL_PSH_MSL_H

/* Comes first in the shader */
static const char psh_msl_preamble[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "using vec2 = float2;\n"
    "using vec3 = float3;\n"
    "using vec4 = float4;\n"
    "using ivec2 = int2;\n"
    "using ivec4 = int4;\n"
    "using uvec4 = uint4;\n"
    "using bvec4 = bool4;\n"
    "using mat2 = float2x2;\n"
    /* GLSL converts the bounds to the type of the value; MSL does not */
    "template<typename T, typename L, typename H>\n"
    "inline T psh_clamp(T x, L lo, H hi) { return clamp(x, T(lo), T(hi)); }\n"
    "template<typename T, typename Y>\n"
    "inline T psh_max(T x, Y y) { return max(x, T(y)); }\n"
    "inline float uintBitsToFloat(uint u) { return as_type<float>(u); }\n"
    "inline uint floatBitsToUint(float f) { return as_type<uint>(f); }\n"
    "inline bool2 lessThan(float2 a, float2 b) { return a < b; }\n"
    "inline bool2 greaterThanEqual(float2 a, float2 b) { return a >= b; }\n"
    /* "precise" in GLSL: keep the compiler from rearranging these */
    "#define precise\n"
    "[[clang::optnone]] float psh_mul(float l, float r) "
    "{ return fma(l, r, 0.0); }\n"
    "[[clang::optnone]] float psh_add(float l, float r) "
    "{ return fma(1.0, l, r); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "psh_texture(texture2d<T> t, sampler s, float2 c) "
    "{ return t.sample(s, c); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "psh_texture(texture3d<T> t, sampler s, float3 c) "
    "{ return t.sample(s, c); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "psh_texture(texturecube<T> t, sampler s, float3 c) "
    "{ return t.sample(s, c); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "textureProj(texture2d<T> t, sampler s, float3 c) "
    "{ return t.sample(s, c.xy / c.z); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "textureProj(texture2d<T> t, sampler s, float4 c) "
    "{ return t.sample(s, c.xy / c.w); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "textureProj(texture3d<T> t, sampler s, float4 c) "
    "{ return t.sample(s, c.xyz / c.w); }\n"
    "template<typename T> inline int2\n"
    "textureSize(texture2d<T> t, sampler s, int lod) "
    "{ return int2(t.get_width(lod), t.get_height(lod)); }\n"
    "template<typename T> inline vec<T, 4>\n"
    "texelFetch(texture2d<T> t, sampler s, int2 p, int lod) "
    "{ return t.read(uint2(p), uint(lod)); }\n"
    /* Coordinates of linear textures are in texels */
    "template<typename T> inline float2\n"
    "psh_norm(float2 c, texture2d<T> t, sampler s, float scale)\n"
    "{ return c / (float2(textureSize(t, s, 0)) / scale); }\n"
    "template<typename T> inline float3\n"
    "psh_norm(float3 c, texture2d<T> t, sampler s, float scale)\n"
    "{ return float3(psh_norm(c.xy, t, s, scale), c.z); }\n"
    "template<typename T> inline float4\n"
    "psh_norm(float4 c, texture2d<T> t, sampler s, float scale)\n"
    "{ return float4(psh_norm(c.xy, t, s, scale), 0.0, c.w); }\n"
    "#define clamp psh_clamp\n"
    "#define max psh_max\n";

#endif
