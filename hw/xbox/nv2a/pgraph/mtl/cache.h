/*
 * Geforce NV2A PGRAPH Metal Renderer: translated shaders kept on disk
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_CACHE_H
#define HW_XBOX_NV2A_PGRAPH_MTL_CACHE_H

#include "translate.h"

/* NULL if the directory cannot be used or the user turned caching off */
char *pgraph_mtl_cache_open(void);

/* File that holds the translation of this GLSL. Free with g_free(). */
char *pgraph_mtl_cache_path(const char *dir, bool fragment, const char *glsl);

/* Returns the MSL and fills in the layout, or NULL if there is no entry */
char *pgraph_mtl_cache_load(const char *path, MtlShaderLayout *layout);

void pgraph_mtl_cache_store(const char *path, const MtlShaderLayout *layout,
                            const char *msl);

#endif
