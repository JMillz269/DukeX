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

void pgraph_mtl_translate_init(void);
void pgraph_mtl_translate_finalize(void);

/*
 * Translate Vulkan-flavored GLSL to Metal Shading Language, whose entry point
 * is "main0". Buffer and texture indices match the GLSL bindings. Returns
 * NULL and sets *error on failure. Free both strings with g_free().
 */
char *pgraph_mtl_translate_glsl(bool fragment, const char *glsl, char **error);

#endif
