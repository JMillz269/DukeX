/*
 * Geforce NV2A PGRAPH Metal Renderer: guest shaders
 *
 * Builds the Metal shaders each draw would need and checks that they link.
 * Nothing is drawn with them yet, and no geometry shader stage exists.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "qemu/fast-hash.h"
#include "qemu/mstring.h"
#include "hw/xbox/nv2a/pgraph/glsl/shaders.h"
#include "translate.h"

/* Vertex buffers will use indices 0 to 15, one per attribute */
#define VSH_UBO_BINDING 16
#define PSH_UBO_BINDING 0
#define PSH_TEX_BINDING 1

#define MAX_LOGGED_FAILURES 4

static guint shader_state_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(ShaderState));
}

static gboolean shader_state_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(ShaderState));
}

static void destroy_shader(gpointer shader)
{
    mtl_shader_destroy(shader);
}

void pgraph_mtl_init_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_translate_init();
    r->shader_states = g_hash_table_new_full(shader_state_hash,
                                             shader_state_equal, g_free, NULL);
    /* Keyed by GLSL source; a NULL value records a shader that failed */
    r->vertex_shaders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              destroy_shader);
    r->fragment_shaders = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, destroy_shader);
}

void pgraph_mtl_finalize_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    r->shader_state = NULL;
    g_hash_table_destroy(r->shader_states);
    g_hash_table_destroy(r->vertex_shaders);
    g_hash_table_destroy(r->fragment_shaders);
    pgraph_mtl_translate_finalize();
}

static void log_failure(PGRAPHMtlState *r, const char *what, const char *error,
                        const char *glsl, const char *msl)
{
    if (r->logged_shader_failures >= MAX_LOGGED_FAILURES) {
        return;
    }
    r->logged_shader_failures++;

    fprintf(stderr, "xemu_ios: metal: %s failed: %s\n", what,
            error ? error : "unknown error");
    if (glsl) {
        fprintf(stderr, "--- GLSL ---\n%s\n", glsl);
    }
    if (msl) {
        fprintf(stderr, "--- MSL ---\n%s\n", msl);
    }
}

static MtlShader *get_shader(PGRAPHMtlState *r, bool fragment, MString *code)
{
    GHashTable *cache = fragment ? r->fragment_shaders : r->vertex_shaders;
    const char *glsl = mstring_get_str(code);
    gpointer value;

    if (g_hash_table_lookup_extended(cache, glsl, NULL, &value)) {
        return value;
    }

    const char *what = fragment ? "fragment shader" : "vertex shader";
    char *error = NULL;
    MtlShader *shader = NULL;

    char *msl = pgraph_mtl_translate_glsl(fragment, glsl, &error);
    if (msl) {
        char compile_error[1024] = "";
        shader = mtl_shader_create(r->backend, msl, compile_error,
                                   sizeof(compile_error));
        if (!shader) {
            error = g_strdup(compile_error);
        }
    }

    if (shader) {
        if (fragment) {
            r->stats.fragment_shaders++;
        } else {
            r->stats.vertex_shaders++;
        }
    } else {
        r->stats.failed_shaders++;
        r->total_failed_shaders++;
        log_failure(r, what, error, glsl, msl);
    }

    g_free(msl);
    g_free(error);
    g_hash_table_insert(cache, g_strdup(glsl), shader);
    return shader;
}

static void build_shaders(PGRAPHState *pg, const ShaderState *state)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    int64_t start = g_get_monotonic_time();

    GenVshGlslOptions vsh_opts = {
        .vulkan = true,
        .ubo_binding = VSH_UBO_BINDING,
    };
    MString *vsh_code = pgraph_glsl_gen_vsh(&state->vsh, vsh_opts);

    GenPshGlslOptions psh_opts = {
        .vulkan = true,
        .ubo_binding = PSH_UBO_BINDING,
        .tex_binding = PSH_TEX_BINDING,
    };
    MString *psh_code = pgraph_glsl_gen_psh(&state->psh, psh_opts);

    MtlShader *vertex = get_shader(r, false, vsh_code);
    MtlShader *fragment = get_shader(r, true, psh_code);

    if (vertex && fragment) {
        /* Compressed attributes are read as integers, the rest as floats */
        unsigned int int_attrs = state->vsh.compressed_attrs;
        unsigned int float_attrs =
            0xFFFF & ~(state->vsh.uniform_attrs | int_attrs);
        char error[1024] = "";

        if (!mtl_shader_link_check(r->backend, vertex, fragment, float_attrs,
                                   int_attrs, error, sizeof(error))) {
            r->stats.failed_links++;
            r->total_failed_links++;
            log_failure(r, "pipeline link", error, mstring_get_str(vsh_code),
                        mstring_get_str(psh_code));
        }
    }

    if (pgraph_glsl_need_geom(&state->geom)) {
        r->stats.geometry_states++;
    }

    mstring_unref(vsh_code);
    mstring_unref(psh_code);
    r->stats.shader_us += g_get_monotonic_time() - start;
}

/*
 * The shaders depend on how vertex attributes are fed to them. Classify them
 * as the Vulkan renderer does. Returns false if there is nothing to draw.
 */
static bool classify_attributes(PGRAPHState *pg)
{
    bool arrays = pg->draw_arrays_length || pg->inline_elements_length;
    bool inline_buffer = !arrays && pg->inline_buffer_length;
    bool inline_array = !arrays && !inline_buffer && pg->inline_array_length;

    if (!arrays && !inline_buffer && !inline_array) {
        return false;
    }

    pg->compressed_attrs = 0;
    pg->uniform_attrs = 0;
    pg->swizzle_attrs = 0;

    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        const VertexAttribute *attr = &pg->vertex_attributes[i];

        if (inline_buffer) {
            if (!attr->inline_buffer_populated) {
                pg->uniform_attrs |= 1 << i;
            }
            continue;
        }

        if (!attr->count || (arrays && !attr->stride)) {
            pg->uniform_attrs |= 1 << i;
        } else if (attr->format ==
                   NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D) {
            pg->swizzle_attrs |= 1 << i;
        } else if (attr->format ==
                   NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP) {
            pg->compressed_attrs |= 1 << i;
        }
    }

    return true;
}

void pgraph_mtl_prepare_draw_shaders(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    uint32_t control_0 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0);
    bool color_write = control_0 & (NV_PGRAPH_CONTROL_0_ALPHA_WRITE_ENABLE |
                                    NV_PGRAPH_CONTROL_0_RED_WRITE_ENABLE |
                                    NV_PGRAPH_CONTROL_0_GREEN_WRITE_ENABLE |
                                    NV_PGRAPH_CONTROL_0_BLUE_WRITE_ENABLE);
    bool depth_test = control_0 & NV_PGRAPH_CONTROL_0_ZENABLE;
    bool stencil_test = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_1) &
                        NV_PGRAPH_CONTROL_1_STENCIL_TEST_ENABLE;

    if (!(color_write || depth_test || stencil_test) ||
        !classify_attributes(pg)) {
        return;
    }

    if (r->shader_state &&
        !pgraph_glsl_check_shader_state_dirty(pg, r->shader_state)) {
        return;
    }

    ShaderState state = pgraph_glsl_get_shader_state(pg);
    pgraph_clear_dirty_reg_map(pg);

    ShaderState *known = g_hash_table_lookup(r->shader_states, &state);
    if (!known) {
        known = g_memdup2(&state, sizeof(state));
        g_hash_table_add(r->shader_states, known);
        r->stats.shader_states++;
        build_shaders(pg, known);
    }
    r->shader_state = known;
}
