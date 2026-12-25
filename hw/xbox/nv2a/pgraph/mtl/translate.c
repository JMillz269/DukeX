/*
 * Geforce NV2A PGRAPH Metal Renderer: shader translation
 *
 * GLSL to SPIR-V with glslang, then SPIR-V to MSL with SPIRV-Cross. Shaders
 * can also be written in MSL directly (see glsl/psh-msl.h and vsh-msl.h).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include <glslang/Include/glslang_c_interface.h>
#include <spirv_cross_c.h>

#include "glslang-limits.h"
#include "translate.h"
#include "translate-msl.h"

void pgraph_mtl_translate_init(void)
{
    glslang_initialize_process();
}

void pgraph_mtl_translate_finalize(void)
{
    glslang_finalize_process();
}

static uint32_t *compile_to_spirv(glslang_stage_t stage, const char *glsl,
                                  size_t *num_words, char **error)
{
    const glslang_input_t input = {
        .language = GLSLANG_SOURCE_GLSL,
        .stage = stage,
        .client = GLSLANG_CLIENT_VULKAN,
        .client_version = GLSLANG_TARGET_VULKAN_1_3,
        .target_language = GLSLANG_TARGET_SPV,
        .target_language_version = GLSLANG_TARGET_SPV_1_6,
        .code = glsl,
        .default_version = 460,
        .default_profile = GLSLANG_NO_PROFILE,
        .messages = GLSLANG_MSG_DEFAULT_BIT,
        .resource = &resource_limits,
    };
    uint32_t *words = NULL;

    glslang_shader_t *shader = glslang_shader_create(&input);
    glslang_program_t *program = NULL;

    if (!glslang_shader_preprocess(shader, &input) ||
        !glslang_shader_parse(shader, &input)) {
        *error = g_strdup_printf("GLSL: %s",
                                 glslang_shader_get_info_log(shader));
        goto out;
    }

    program = glslang_program_create();
    glslang_program_add_shader(program, shader);
    if (!glslang_program_link(program, GLSLANG_MSG_SPV_RULES_BIT |
                                           GLSLANG_MSG_VULKAN_RULES_BIT)) {
        *error = g_strdup_printf("GLSL link: %s",
                                 glslang_program_get_info_log(program));
        goto out;
    }

    glslang_program_SPIRV_generate(program, stage);
    *num_words = glslang_program_SPIRV_get_size(program);
    words = g_new(uint32_t, *num_words);
    glslang_program_SPIRV_get(program, words);

out:
    if (program) {
        glslang_program_delete(program);
    }
    glslang_shader_delete(shader);
    return words;
}

static bool reflect_uniforms(spvc_compiler compiler, spvc_resources resources,
                             MtlShaderLayout *layout)
{
    const spvc_reflected_resource *blocks = NULL;
    size_t num_blocks = 0;

    if (spvc_resources_get_resource_list_for_type(
            resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, &blocks,
            &num_blocks) != SPVC_SUCCESS) {
        return false;
    }
    if (!num_blocks) {
        return true;
    }

    spvc_type_id block_id = blocks[0].base_type_id;
    spvc_type block = spvc_compiler_get_type_handle(compiler, block_id);
    unsigned int num_members = spvc_type_get_num_member_types(block);
    size_t size = 0;

    if (num_members > MTL_MAX_UNIFORMS ||
        spvc_compiler_get_declared_struct_size(compiler, block, &size) !=
            SPVC_SUCCESS) {
        return false;
    }
    layout->uniform_size = ROUND_UP(size, 16);

    for (unsigned int i = 0; i < num_members; i++) {
        MtlUniform *u = &layout->uniforms[layout->num_uniforms++];
        spvc_type member = spvc_compiler_get_type_handle(
            compiler, spvc_type_get_member_type(block, i));
        unsigned int columns = spvc_type_get_columns(member);
        bool is_array = spvc_type_get_num_array_dimensions(member) > 0;
        unsigned int elements =
            is_array ? spvc_type_get_array_dimension(member, 0) : 1;

        snprintf(u->name, sizeof(u->name), "%s",
                 spvc_compiler_get_member_name(compiler, block_id, i));
        u->components = spvc_type_get_vector_size(member);
        u->vectors = elements * columns;

        if (spvc_compiler_type_struct_member_offset(
                compiler, block, i, &u->offset) != SPVC_SUCCESS) {
            return false;
        }
        if (columns > 1) {
            /* Array elements of a std140 matrix follow on from each other */
            if (spvc_compiler_type_struct_member_matrix_stride(
                    compiler, block, i, &u->stride) != SPVC_SUCCESS) {
                return false;
            }
        } else if (is_array) {
            if (spvc_compiler_type_struct_member_array_stride(
                    compiler, block, i, &u->stride) != SPVC_SUCCESS) {
                return false;
            }
        } else {
            u->stride = u->components * 4;
        }
    }
    return true;
}

static bool reflect_samplers(spvc_compiler compiler, spvc_resources resources,
                             int tex_binding, MtlShaderLayout *layout)
{
    const spvc_reflected_resource *images = NULL;
    size_t num_images = 0;

    if (spvc_resources_get_resource_list_for_type(
            resources, SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, &images,
            &num_images) != SPVC_SUCCESS) {
        return false;
    }

    for (size_t i = 0; i < num_images; i++) {
        int slot = (int)spvc_compiler_get_decoration(compiler, images[i].id,
                                                     SpvDecorationBinding) -
                   tex_binding;
        if (slot < 0 || slot >= 2 * MTL_NUM_TEXTURES) {
            return false;
        }
        if (slot >= MTL_NUM_TEXTURES) {
            continue; /* As the first sampler: see PshState.blend_border */
        }

        spvc_type type =
            spvc_compiler_get_type_handle(compiler, images[i].base_type_id);
        spvc_type sampled = spvc_compiler_get_type_handle(
            compiler, spvc_type_get_image_sampled_type(type));

        switch (spvc_type_get_image_dimension(type)) {
        case SpvDim3D:
            layout->samplers[slot] = MTL_SAMPLER_3D;
            break;
        case SpvDimCube:
            layout->samplers[slot] = MTL_SAMPLER_CUBE;
            break;
        default:
            layout->samplers[slot] =
                spvc_type_get_basetype(sampled) == SPVC_BASETYPE_UINT32 ?
                    MTL_SAMPLER_2D_UINT :
                    MTL_SAMPLER_2D;
            break;
        }
    }
    return true;
}

static char *spirv_to_msl(const uint32_t *words, size_t num_words,
                          int tex_binding, MtlShaderLayout *layout,
                          char **error)
{
    spvc_resources resources = NULL;
    spvc_context context = NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler compiler = NULL;
    spvc_compiler_options options = NULL;
    const char *source = NULL;
    char *msl = NULL;

    if (spvc_context_create(&context) != SPVC_SUCCESS) {
        *error = g_strdup("SPIRV-Cross: no context");
        return NULL;
    }

    if (spvc_context_parse_spirv(context, words, num_words, &ir) !=
            SPVC_SUCCESS ||
        spvc_context_create_compiler(context, SPVC_BACKEND_MSL, ir,
                                     SPVC_CAPTURE_MODE_TAKE_OWNERSHIP,
                                     &compiler) != SPVC_SUCCESS ||
        spvc_compiler_create_compiler_options(compiler, &options) !=
            SPVC_SUCCESS) {
        goto fail;
    }

    /* MSL 3.0 is available from iOS 16, the oldest version supported */
    spvc_compiler_options_set_uint(options, SPVC_COMPILER_OPTION_MSL_VERSION,
                                   SPVC_MAKE_MSL_VERSION(3, 0, 0));
    spvc_compiler_options_set_uint(options, SPVC_COMPILER_OPTION_MSL_PLATFORM,
                                   SPVC_MSL_PLATFORM_IOS);
    spvc_compiler_options_set_bool(
        options, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, SPVC_TRUE);
    /* The shaders produce Vulkan clip space, which has Y pointing down */
    spvc_compiler_options_set_bool(options,
                                   SPVC_COMPILER_OPTION_FLIP_VERTEX_Y,
                                   SPVC_TRUE);

    if (spvc_compiler_install_compiler_options(compiler, options) !=
            SPVC_SUCCESS ||
        spvc_compiler_compile(compiler, &source) != SPVC_SUCCESS) {
        goto fail;
    }

    if (spvc_compiler_create_shader_resources(compiler, &resources) !=
            SPVC_SUCCESS ||
        !reflect_uniforms(compiler, resources, layout) ||
        !reflect_samplers(compiler, resources, tex_binding, layout)) {
        *error = g_strdup("SPIRV-Cross: unexpected shader resources");
        spvc_context_destroy(context);
        return NULL;
    }

    msl = g_strdup(source);
    spvc_context_destroy(context);
    return msl;

fail:
    *error = g_strdup_printf("SPIRV-Cross: %s",
                             spvc_context_get_last_error_string(context));
    spvc_context_destroy(context);
    return NULL;
}

char *pgraph_mtl_translate_glsl(bool fragment, const char *glsl,
                                int tex_binding, MtlShaderLayout *layout,
                                char **error)
{
    size_t num_words = 0;
    *error = NULL;
    memset(layout, 0, sizeof(*layout));

    g_autofree uint32_t *words = compile_to_spirv(
        fragment ? GLSLANG_STAGE_FRAGMENT : GLSLANG_STAGE_VERTEX, glsl,
        &num_words, error);

    return words ? spirv_to_msl(words, num_words, tex_binding, layout, error) :
                   NULL;
}

/*
 * Directly written shaders declare the uniform struct with MSL's own types,
 * laid out as MSL lays those out. skip has a bit for each member left out.
 */
static void msl_layout(const UniformInfo *infos, int num_infos, uint32_t skip,
                       MtlShaderLayout *layout)
{
    uint32_t offset = 0;

    memset(layout, 0, sizeof(*layout));

    for (int i = 0; i < num_infos; i++) {
        const UniformInfo *info = &infos[i];
        uint32_t columns = 1, size, align;

        if (skip & (1u << i)) {
            continue;
        }
        MtlUniform *u = &layout->uniforms[layout->num_uniforms++];

        switch (info->type) {
        case UniformElementType_float:
        case UniformElementType_int:
        case UniformElementType_uint:
            u->components = 1;
            size = align = 4;
            break;
        case UniformElementType_vec2:
            u->components = 2;
            size = align = 8;
            break;
        case UniformElementType_vec3:
            u->components = 3;
            size = align = 16;
            break;
        case UniformElementType_vec4:
        case UniformElementType_ivec4:
            u->components = 4;
            size = align = 16;
            break;
        case UniformElementType_mat2:
            u->components = 2;
            columns = 2;
            size = 16;
            align = 8;
            break;
        default:
            g_assert_not_reached();
        }

        snprintf(u->name, sizeof(u->name), "%s", info->name);
        u->vectors = info->count * columns;
        u->stride = size / columns;
        u->offset = ROUND_UP(offset, align);
        offset = u->offset + size * info->count;
    }
    layout->uniform_size = ROUND_UP(offset, 16);
}

char *pgraph_mtl_gen_vsh_msl(const VshState *state, GenVshGlslOptions opts,
                             MtlShaderLayout *layout)
{
    QEMU_BUILD_BUG_ON(VshUniform__COUNT > MTL_MAX_UNIFORMS);

    opts.msl = true;
    MString *code = pgraph_glsl_gen_vsh(state, opts);
    char *msl = g_strdup(mstring_get_str(code));
    mstring_unref(code);

    uint32_t skip = 0;
    if (!state->uniform_attrs) {
        skip |= 1u << VshUniform_inlineValue;
    }
    if (!pgraph_glsl_vsh_has_light_type(state, opts)) {
        skip |= 1u << VshUniform_lightType;
    }
    msl_layout(VshUniformInfo, VshUniform__COUNT, skip, layout);
    return msl;
}

char *pgraph_mtl_gen_psh_msl(const PshState *state, GenPshGlslOptions opts,
                             MtlShaderLayout *layout)
{
    const char *samplers[MTL_NUM_TEXTURES] = { 0 };

    opts.msl = true;
    opts.msl_sampler_types = samplers;
    MString *code = pgraph_glsl_gen_psh(state, opts);
    if (!code) {
        return NULL;
    }
    char *msl = g_strdup(mstring_get_str(code));
    mstring_unref(code);

    QEMU_BUILD_BUG_ON(PshUniform__COUNT > MTL_MAX_UNIFORMS);
    uint32_t skip = 0;
    if (!pgraph_glsl_psh_has_border_color(state)) {
        skip |= 1u << PshUniform_borderColor;
    }
    msl_layout(PshUniformInfo, PshUniform__COUNT, skip, layout);
    for (int i = 0; i < MTL_NUM_TEXTURES; i++) {
        if (!samplers[i]) {
            continue;
        }
        layout->samplers[i] =
            !strcmp(samplers[i], "usampler2D") ? MTL_SAMPLER_2D_UINT :
            !strcmp(samplers[i], "sampler3D") ? MTL_SAMPLER_3D :
            !strcmp(samplers[i], "samplerCube") ? MTL_SAMPLER_CUBE :
                                                  MTL_SAMPLER_2D;
    }
    return msl;
}
