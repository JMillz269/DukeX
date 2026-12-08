/*
 * Geforce NV2A PGRAPH Metal Renderer: shader translation
 *
 * GLSL to SPIR-V with glslang, then SPIR-V to MSL with SPIRV-Cross.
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

static char *spirv_to_msl(const uint32_t *words, size_t num_words,
                          char **error)
{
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

    msl = g_strdup(source);
    spvc_context_destroy(context);
    return msl;

fail:
    *error = g_strdup_printf("SPIRV-Cross: %s",
                             spvc_context_get_last_error_string(context));
    spvc_context_destroy(context);
    return NULL;
}

char *pgraph_mtl_translate_glsl(bool fragment, const char *glsl, char **error)
{
    size_t num_words = 0;
    *error = NULL;

    g_autofree uint32_t *words = compile_to_spirv(
        fragment ? GLSLANG_STAGE_FRAGMENT : GLSLANG_STAGE_VERTEX, glsl,
        &num_words, error);

    return words ? spirv_to_msl(words, num_words, error) : NULL;
}
