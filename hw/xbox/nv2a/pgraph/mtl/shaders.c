/*
 * Geforce NV2A PGRAPH Metal Renderer: guest shaders
 *
 * Builds the Metal shaders each draw needs and fills their uniforms. There is
 * no geometry shader stage.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "cache.h"
#include "qemu/fast-hash.h"
#include "qemu/mstring.h"

#define MAX_LOGGED_FAILURES 4

static guint shader_state_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(ShaderState));
}

static gboolean shader_state_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(ShaderState));
}

static void destroy_guest_shader(gpointer value)
{
    MtlGuestShader *shader = value;

    mtl_shader_destroy(shader->shader);
    g_free(shader);
}

void pgraph_mtl_init_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_translate_init();
    r->shader_cache_dir = pgraph_mtl_cache_open();
    fprintf(stderr, "xemu_ios: metal: shader disk cache %s\n",
            r->shader_cache_dir ? r->shader_cache_dir : "off");
    /* The key is the state held inside the program */
    r->programs = g_hash_table_new_full(shader_state_hash, shader_state_equal,
                                        NULL, g_free);
    /* Keyed by GLSL source */
    r->vertex_shaders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              destroy_guest_shader);
    r->fragment_shaders = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, destroy_guest_shader);
}

void pgraph_mtl_finalize_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    r->program = NULL;
    g_hash_table_destroy(r->programs);
    g_hash_table_destroy(r->vertex_shaders);
    g_hash_table_destroy(r->fragment_shaders);
    g_free(r->shader_cache_dir);
    pgraph_mtl_translate_finalize();
}

void pgraph_mtl_log_shader_failure(PGRAPHMtlState *r, const char *what,
                                   const char *error, const char *glsl,
                                   const char *msl)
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

static int find_uniform(const MtlShaderLayout *layout, const char *name)
{
    for (unsigned int i = 0; i < layout->num_uniforms; i++) {
        if (!strcmp(layout->uniforms[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static MtlShader *compile_msl(PGRAPHMtlState *r, const char *msl,
                              char **error)
{
    int64_t start = g_get_monotonic_time();
    char message[1024] = "";
    MtlShader *shader =
        mtl_shader_create(r->backend, msl, message, sizeof(message));
    if (!shader && error) {
        *error = g_strdup(message);
    }
    r->stats.compile_us += g_get_monotonic_time() - start;
    return shader;
}

/* Always returns an entry; its shader is NULL if it could not be built. */
static MtlGuestShader *get_shader(PGRAPHMtlState *r, bool fragment,
                                  MString *code)
{
    GHashTable *cache = fragment ? r->fragment_shaders : r->vertex_shaders;
    const char *glsl = mstring_get_str(code);

    MtlGuestShader *entry = g_hash_table_lookup(cache, glsl);
    if (entry) {
        return entry;
    }
    entry = g_new0(MtlGuestShader, 1);

    const char *what = fragment ? "fragment shader" : "vertex shader";
    char *error = NULL;
    char *msl = NULL;
    g_autofree char *path =
        r->shader_cache_dir ?
            pgraph_mtl_cache_path(r->shader_cache_dir, fragment, glsl) :
            NULL;

    if (path) {
        msl = pgraph_mtl_cache_load(path, &entry->layout);
        if (msl) {
            entry->shader = compile_msl(r, msl, NULL);
        }
    }

    if (entry->shader) {
        r->stats.cache_hits++;
    } else {
        /* Not cached, or what was cached no longer compiles */
        g_free(msl);
        int64_t start = g_get_monotonic_time();
        msl = pgraph_mtl_translate_glsl(fragment, glsl,
                                        MTL_FIRST_TEXTURE_INDEX,
                                        &entry->layout, &error);
        r->stats.translate_us += g_get_monotonic_time() - start;
        if (msl) {
            entry->shader = compile_msl(r, msl, &error);
        }
        if (entry->shader && path) {
            pgraph_mtl_cache_store(path, &entry->layout, msl);
        }
        r->stats.cache_misses++;
    }

    if (entry->shader) {
        if (fragment) {
            r->stats.fragment_shaders++;
            for (int i = 0; i < PshUniform__COUNT; i++) {
                entry->locs[i] =
                    find_uniform(&entry->layout, PshUniformInfo[i].name);
            }
        } else {
            r->stats.vertex_shaders++;
            for (int i = 0; i < VshUniform__COUNT; i++) {
                entry->locs[i] =
                    find_uniform(&entry->layout, VshUniformInfo[i].name);
            }
        }
    } else {
        r->stats.failed_shaders++;
        r->total_failed_shaders++;
        pgraph_mtl_log_shader_failure(r, what, error, glsl, msl);
    }

    g_free(msl);
    g_free(error);
    g_hash_table_insert(cache, g_strdup(glsl), entry);
    return entry;
}

static void build_program(PGRAPHMtlState *r, MtlProgram *program)
{
    int64_t start = g_get_monotonic_time();

    GenVshGlslOptions vsh_opts = {
        .vulkan = true,
        .ubo_binding = MTL_VERTEX_UNIFORM_INDEX,
    };
    MString *vsh_code = pgraph_glsl_gen_vsh(&program->state.vsh, vsh_opts);

    static int shadow_pcf = -1;
    if (shadow_pcf < 0) {
        const char *env = getenv("XEMU_IOS_SHADOW_PCF");
        shadow_pcf = !env || strcmp(env, "0");
    }
    GenPshGlslOptions psh_opts = {
        .vulkan = true,
        .shadow_pcf = shadow_pcf,
        .ubo_binding = MTL_FRAGMENT_UNIFORM_INDEX,
        .tex_binding = MTL_FIRST_TEXTURE_INDEX,
    };
    MString *psh_code = pgraph_glsl_gen_psh(&program->state.psh, psh_opts);

    program->vsh = get_shader(r, false, vsh_code);
    program->psh = get_shader(r, true, psh_code);

    mstring_unref(vsh_code);
    mstring_unref(psh_code);
    r->stats.shader_us += g_get_monotonic_time() - start;
}

/*
 * The program for the current state. The attribute masks in pg must already
 * describe the draw.
 */
MtlProgram *pgraph_mtl_get_program(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (r->program &&
        !pgraph_glsl_check_shader_state_dirty(pg, &r->program->state)) {
        return r->program;
    }

    ShaderState state = pgraph_glsl_get_shader_state(pg);
    pgraph_clear_dirty_reg_map(pg);

    MtlProgram *program = g_hash_table_lookup(r->programs, &state);
    if (!program) {
        program = g_new0(MtlProgram, 1);
        memcpy(&program->state, &state, sizeof(state));
        build_program(r, program);
        g_hash_table_insert(r->programs, &program->state, program);
        r->stats.shader_states++;
    }
    r->program = program;
    return program;
}

static void copy_uniforms(uint8_t *dst, const MtlGuestShader *shader,
                          const UniformInfo *info, const void *values,
                          int count)
{
    for (int i = 0; i < count; i++) {
        if (shader->locs[i] < 0) {
            continue;
        }

        const MtlUniform *u = &shader->layout.uniforms[shader->locs[i]];
        const uint8_t *src = (const uint8_t *)values + info[i].val_offs;
        size_t vector_size = u->components * 4;
        size_t vectors = MIN(u->vectors,
                             info[i].size * info[i].count / vector_size);

        for (size_t k = 0; k < vectors; k++) {
            size_t at = u->offset + k * u->stride;
            if (at + vector_size > shader->layout.uniform_size) {
                break;
            }
            memcpy(dst + at, src + k * vector_size, vector_size);
        }
    }
}

/* Each buffer must hold its shader's uniform_size bytes. */
void pgraph_mtl_write_uniforms(PGRAPHState *pg, const MtlProgram *program,
                               uint8_t *vertex, uint8_t *fragment)
{
    if (program->vsh->layout.uniform_size) {
        VshUniformValues values;
        pgraph_glsl_set_vsh_uniform_values(pg, &program->state.vsh,
                                           program->vsh->locs, &values);
        memset(vertex, 0, program->vsh->layout.uniform_size);
        copy_uniforms(vertex, program->vsh, VshUniformInfo, &values,
                      VshUniform__COUNT);
    }

    if (program->psh->layout.uniform_size) {
        PshUniformValues values;
        pgraph_glsl_set_psh_uniform_values(pg, program->psh->locs, &values);
        for (int i = 0; i < 4; i++) {
            values.texScale[i] = 1.0f;
        }
        memset(fragment, 0, program->psh->layout.uniform_size);
        copy_uniforms(fragment, program->psh, PshUniformInfo, &values,
                      PshUniform__COUNT);
    }
}
