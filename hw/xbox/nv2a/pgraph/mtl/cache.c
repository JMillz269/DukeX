/*
 * Geforce NV2A PGRAPH Metal Renderer: translated shaders kept on disk
 *
 * Translating GLSL to MSL happens in this process, so nothing in the system
 * remembers it. One file per shader holds the MSL and its layout. Compiled
 * Metal code is left to the system's own cache.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/fast-hash.h"
#include "ui/xemu-settings.h"

#include "cache.h"

/*
 * Raise this when translate.c would produce something else for the same GLSL,
 * including after a SPIRV-Cross or glslang update.
 */
#define CACHE_VERSION 1
#define CACHE_MAGIC 0x4c534d58 /* "XMSL" */
#define MAX_MSL_SIZE (1024 * 1024)

typedef struct CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t layout_size;
    uint32_t msl_size; /* Including the terminator */
    uint64_t hash;     /* Of everything after the header */
} CacheHeader;

char *pgraph_mtl_cache_open(void)
{
    if (!g_config.perf.cache_shaders) {
        return NULL;
    }

    /* The iOS app names the folder, so that it can clear it */
    const char *override = getenv("XEMU_IOS_METAL_SHADER_CACHE_DIR");
    char *dir = override && override[0] ?
                    g_strdup(override) :
                    g_strdup_printf("%sshader_cache/metal",
                                    xemu_settings_get_base_path());
    if (g_mkdir_with_parents(dir, 0755)) {
        g_free(dir);
        return NULL;
    }
    return dir;
}

char *pgraph_mtl_cache_path(const char *dir, bool fragment, const char *glsl)
{
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(sum, (const guchar *)glsl, -1);
    char *path = g_strdup_printf("%s/%s.%s", dir, g_checksum_get_string(sum),
                                 fragment ? "frag" : "vert");
    g_checksum_free(sum);
    return path;
}

static bool valid_layout(const MtlShaderLayout *layout)
{
    if (layout->num_uniforms > MTL_MAX_UNIFORMS) {
        return false;
    }
    for (unsigned int i = 0; i < layout->num_uniforms; i++) {
        if (!memchr(layout->uniforms[i].name, 0,
                    sizeof(layout->uniforms[i].name))) {
            return false;
        }
    }
    return true;
}

char *pgraph_mtl_cache_load(const char *path, MtlShaderLayout *layout)
{
    g_autofree char *data = NULL;
    gsize size = 0;
    CacheHeader header;
    const size_t fixed = sizeof(header) + sizeof(*layout);

    if (!g_file_get_contents(path, &data, &size, NULL) || size <= fixed) {
        return NULL;
    }
    memcpy(&header, data, sizeof(header));

    if (header.magic != CACHE_MAGIC || header.version != CACHE_VERSION ||
        header.layout_size != sizeof(*layout) ||
        header.msl_size > MAX_MSL_SIZE || size != fixed + header.msl_size ||
        data[size - 1] != '\0' ||
        header.hash != fast_hash((const uint8_t *)data + sizeof(header),
                                 size - sizeof(header))) {
        return NULL;
    }

    memcpy(layout, data + sizeof(header), sizeof(*layout));
    if (!valid_layout(layout)) {
        return NULL;
    }
    return g_strdup(data + fixed);
}

void pgraph_mtl_cache_store(const char *path, const MtlShaderLayout *layout,
                            const char *msl)
{
    size_t msl_size = strlen(msl) + 1;
    size_t size = sizeof(CacheHeader) + sizeof(*layout) + msl_size;
    if (msl_size > MAX_MSL_SIZE) {
        return;
    }

    g_autofree uint8_t *data = g_malloc(size);
    uint8_t *payload = data + sizeof(CacheHeader);
    memcpy(payload, layout, sizeof(*layout));
    memcpy(payload + sizeof(*layout), msl, msl_size);

    CacheHeader header = {
        .magic = CACHE_MAGIC,
        .version = CACHE_VERSION,
        .layout_size = sizeof(*layout),
        .msl_size = msl_size,
        .hash = fast_hash(payload, size - sizeof(header)),
    };
    memcpy(data, &header, sizeof(header));

    /* Written to a temporary file and renamed, so never seen half done */
    g_file_set_contents(path, (const char *)data, size, NULL);
}
