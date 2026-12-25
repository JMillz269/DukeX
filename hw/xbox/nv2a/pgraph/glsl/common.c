/*
 * Geforce NV2A PGRAPH GLSL Shader Generator
 *
 * Copyright (c) 2024-2025 Matt Borgerson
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

#include "common.h"
#include "hw/xbox/nv2a/pgraph/pgraph.h"

#define DECL_UNIFORM_ELEMENT_NAME(type) #type,
const char *uniform_element_type_to_str[] = {
    UNIFORM_ELEMENT_TYPE_X(DECL_UNIFORM_ELEMENT_NAME)
};

MString *pgraph_glsl_get_vtx_header(MString *out, bool location, bool smooth,
                                    bool in, bool prefix, bool array)
{
    const char *smooth_s = "";
    const char *flat_s = "flat ";
    const char *qualifier_s = smooth ? smooth_s : flat_s;
    const char *in_out_s = in ? "in" : "out";
    const char *float_s = "float";
    const char *vec4_s = "vec4";
    const char *prefix_s = prefix ? "v_" : "";
    const char *suffix_s = array ? "[]" : "";
    const struct {
        const char *qualifier, *type, *name;
    } attr[] = {
        { qualifier_s, vec4_s,  "vtxD0"  },
        { qualifier_s, vec4_s,  "vtxD1"  },
        { qualifier_s, vec4_s,  "vtxB0"  },
        { qualifier_s, vec4_s,  "vtxB1"  },
        { smooth_s,    float_s, "vtxFog" },
        { smooth_s,    vec4_s,  "vtxT0"  },
        { smooth_s,    vec4_s,  "vtxT1"  },
        { smooth_s,    vec4_s,  "vtxT2"  },
        { smooth_s,    vec4_s,  "vtxT3"  },
        { flat_s,      vec4_s,  "vtxPos0" },
        { flat_s,      vec4_s,  "vtxPos1" },
        { flat_s,      vec4_s,  "vtxPos2" },
        { flat_s,      float_s, "triMZ"  },
    };

    for (int i = 0; i < ARRAY_SIZE(attr); i++) {
        if (location) {
            mstring_append_fmt(out, "layout(location = %d) ", i);
        }
        mstring_append_fmt(out, "%s%s %s %s%s%s;\n", attr[i].qualifier,
                           in_out_s, attr[i].type, prefix_s, attr[i].name,
                           suffix_s);
    }

    return out;
}

bool pgraph_glsl_get_polygon_offset(PGRAPHState *pg, float *bias,
                                    float *factor)
{
    *bias = 0.0f;
    *factor = 0.0f;
    if (pg->primitive_mode < PRIM_TYPE_TRIANGLES) {
        return false;
    }

    uint32_t raster = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER);
    uint32_t polygon_mode =
        GET_MASK(raster, NV_PGRAPH_SETUPRASTER_FRONTFACEMODE);
    if (!((polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_FILL &&
           (raster & NV_PGRAPH_SETUPRASTER_POFFSETFILLENABLE)) ||
          (polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_LINE &&
           (raster & NV_PGRAPH_SETUPRASTER_POFFSETLINEENABLE)) ||
          (polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_POINT &&
           (raster & NV_PGRAPH_SETUPRASTER_POFFSETPOINTENABLE)))) {
        return false;
    }

    uint32_t bias_u32 = pgraph_reg_r(pg, NV_PGRAPH_ZOFFSETBIAS);
    uint32_t factor_u32 = pgraph_reg_r(pg, NV_PGRAPH_ZOFFSETFACTOR);
    *bias = *(float *)&bias_u32;
    *factor = *(float *)&factor_u32;
    return true;
}

bool pgraph_glsl_host_depth_only(void)
{
#ifdef CONFIG_IOS
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("XEMU_IOS_DISABLE_SHADER_DEPTH");
        cached = env && env[0] && strcmp(env, "0") != 0;
    }
    return cached;
#else
    return false;
#endif
}

bool pgraph_glsl_w_depth(PGRAPHState *pg)
{
    return pgraph_glsl_host_depth_only() &&
           (pg->zeta_holds_w || (pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) &
                                 NV_PGRAPH_CONTROL_0_Z_PERSPECTIVE_ENABLE));
}

float pgraph_glsl_w_depth_scale(bool z24s8, bool float_depth)
{
    /*
     * The w stored as 1: 16 steps of a 24-bit buffer, less than one of a
     * 16-bit buffer. Float buffers hold w as it is, so there it is fixed.
     */
    const float first = 1.0f / (1 << 20);
    return float_depth ? first / (z24s8 ? f24_max : f16_max) : first;
}

void pgraph_glsl_set_clip_range_uniform_value(PGRAPHState *pg, float clipRange[4])
{
    float zmax;
    switch (pg->surface_shape.zeta_format) {
    case NV097_SET_SURFACE_FORMAT_ZETA_Z16:
        zmax = pg->surface_shape.z_format ? f16_max : (float)0xFFFF;
        break;
    case NV097_SET_SURFACE_FORMAT_ZETA_Z24S8:
        zmax = pg->surface_shape.z_format ? f24_max : (float)0xFFFFFF;
        break;
    default:
        assert(0);
    }

    uint32_t zclip_min = pgraph_reg_r(pg, NV_PGRAPH_ZCLIPMIN);
    uint32_t zclip_max = pgraph_reg_r(pg, NV_PGRAPH_ZCLIPMAX);

    /* Only for pgraph_glsl_w_depth(): the w that is stored as 1 */
    clipRange[0] = zmax * pgraph_glsl_w_depth_scale(
                              pg->surface_shape.zeta_format ==
                                  NV097_SET_SURFACE_FORMAT_ZETA_Z24S8,
                              pg->surface_shape.z_format);
    clipRange[1] = zmax;
    clipRange[2] = *(float *)&zclip_min;
    clipRange[3] = *(float *)&zclip_max;
}
