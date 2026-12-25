/*
 * Geforce NV2A PGRAPH Metal Renderer: textures
 *
 * Decoding follows the Vulkan renderer. Textures are cached by their layout in
 * video memory and re-read when that memory changes. A texture that matches a
 * color render target samples the target's image directly. A Z24S8 depth buffer
 * read as 32-bit color is converted on the GPU; other ways of sampling depth
 * are not handled yet.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "qemu/fast-hash.h"
#include "hw/xbox/nv2a/pgraph/swizzle.h"
#include "hw/xbox/nv2a/pgraph/s3tc.h"

#define MAX_TEXTURE_FRAME_AGE 60
#define MAX_TEXTURE_BYTES (192 * 1024 * 1024)
#define MAX_TEXTURE_SIZE 8192
#define MAX_LEVELS 16

typedef enum Conversion {
    CONVERT_NONE,
    CONVERT_SHARED, /* pgraph_convert_texture_data */
    CONVERT_A4R4G4B4,
    CONVERT_DXT,
} Conversion;

typedef struct Format {
    bool supported;
    MtlTexFormat format;
    Conversion conversion;
    uint8_t swizzle[4]; /* MtlSwizzle */
} Format;

#define S_ID MTL_SWIZZLE_IDENTITY
#define S_0 MTL_SWIZZLE_ZERO
#define S_1 MTL_SWIZZLE_ONE
#define S_R MTL_SWIZZLE_R
#define S_G MTL_SWIZZLE_G
#define S_B MTL_SWIZZLE_B
#define S_A MTL_SWIZZLE_A

#define F(nv, fmt, conv, r, g, b, a)                                          \
    [NV097_SET_TEXTURE_FORMAT_COLOR_##nv] = { true, MTL_TEX_##fmt,            \
                                              CONVERT_##conv,                 \
                                              { S_##r, S_##g, S_##b, S_##a } }

/* The same channel mappings as kelvin_color_format_vk_map */
static const Format formats[66] = {
    F(SZ_Y8, R8, NONE, R, R, R, 1),
    F(SZ_AY8, R8, NONE, R, R, R, R),
    F(SZ_A1R5G5B5, BGR5A1, NONE, ID, ID, ID, ID),
    F(SZ_X1R5G5B5, BGR5A1, NONE, ID, ID, ID, 1),
    F(SZ_A4R4G4B4, BGRA8, A4R4G4B4, ID, ID, ID, ID),
    F(SZ_R5G6B5, B5G6R5, NONE, ID, ID, ID, ID),
    F(SZ_A8R8G8B8, BGRA8, NONE, ID, ID, ID, ID),
    F(SZ_X8R8G8B8, BGRA8, NONE, ID, ID, ID, 1),
    F(SZ_I8_A8R8G8B8, BGRA8, SHARED, ID, ID, ID, ID),
    F(L_DXT1_A1R5G5B5, BC1, DXT, ID, ID, ID, ID),
    F(L_DXT23_A8R8G8B8, BC2, DXT, ID, ID, ID, ID),
    F(L_DXT45_A8R8G8B8, BC3, DXT, ID, ID, ID, ID),
    F(LU_IMAGE_A1R5G5B5, BGR5A1, NONE, ID, ID, ID, ID),
    F(LU_IMAGE_R5G6B5, B5G6R5, NONE, ID, ID, ID, ID),
    F(LU_IMAGE_A8R8G8B8, BGRA8, NONE, ID, ID, ID, ID),
    F(LU_IMAGE_Y8, R8, NONE, R, R, R, 1),
    F(LU_IMAGE_G8B8, RG8, NONE, R, G, R, G),
    F(SZ_A8, R8, NONE, 1, 1, 1, R),
    F(SZ_A8Y8, RG8, NONE, R, R, R, G),
    F(LU_IMAGE_AY8, R8, NONE, R, R, R, R),
    F(LU_IMAGE_X1R5G5B5, BGR5A1, NONE, ID, ID, ID, 1),
    F(LU_IMAGE_A4R4G4B4, BGRA8, A4R4G4B4, ID, ID, ID, ID),
    F(LU_IMAGE_X8R8G8B8, BGRA8, NONE, ID, ID, ID, 1),
    F(LU_IMAGE_A8, R8, NONE, 1, 1, 1, R),
    F(LU_IMAGE_A8Y8, RG8, NONE, R, R, R, G),
    /* Shared conversion gives RGBA8 (upstream 4c236c7061, 03b988c9d7) */
    F(SZ_R6G5B5, RGBA8, SHARED, ID, ID, ID, 1),
    F(SZ_G8B8, RG8, NONE, R, G, R, G),
    F(SZ_R8B8, RG8, NONE, G, R, R, G),
    F(LC_IMAGE_CR8YB8CB8YA8, RGBA8, SHARED, ID, ID, ID, ID),
    F(LC_IMAGE_YB8CR8YA8CB8, RGBA8, SHARED, ID, ID, ID, ID),
    F(SZ_DEPTH_Y16_FIXED, R16, NONE, R, 0, 0, 0),
    F(LU_IMAGE_DEPTH_X8_Y24_FIXED, R32_UINT, NONE, R, 1, 0, 0),
    F(LU_IMAGE_DEPTH_X8_Y24_FLOAT, R32_UINT, NONE, R, 1, 0, 0),
    F(LU_IMAGE_DEPTH_Y16_FIXED, R16, NONE, R, 0, 0, 0),
    F(LU_IMAGE_DEPTH_Y16_FLOAT, R16, NONE, R, 0, 1, 0),
    /* Y16 read as two bytes, as upstream ac72edfc2b */
    F(SZ_Y16, RG8, NONE, 1, G, R, 1),
    F(LU_IMAGE_Y16, RG8, NONE, 1, G, R, 1),
    /* R = YA, G = YB; the pixel shader decodes it (TEX_ENCODING_YB16YA16) */
    F(SZ_YB_16_YA_16, RG16, NONE, ID, ID, ID, ID),
    F(LU_IMAGE_YB16YA16, RG16, NONE, ID, ID, ID, ID),
    F(SZ_A8B8G8R8, RGBA8, NONE, ID, ID, ID, ID),
    F(SZ_B8G8R8A8, RGBA8, NONE, G, B, A, R),
    F(SZ_R8G8B8A8, RGBA8, NONE, A, B, G, R),
    F(LU_IMAGE_A8B8G8R8, RGBA8, NONE, ID, ID, ID, ID),
    F(LU_IMAGE_B8G8R8A8, RGBA8, NONE, G, B, A, R),
    F(LU_IMAGE_R8G8B8A8, RGBA8, NONE, A, B, G, R),
};

/* Everything that determines a decoded texture. Hashed and compared as bytes. */
typedef struct TextureKey {
    TextureShape shape;
    uint64_t addr, length, palette_addr, palette_length;
    uint64_t flip; /* Components stored with their sign bit flipped */
} TextureKey;

struct MtlCachedTexture {
    TextureKey key;
    MtlTexture *texture;
    /* write_seq of the target copied into each level, 0 if none yet */
    uint64_t composite_seq[MTL_COMPOSITE_LEVELS];
    uint64_t hash;
    size_t bytes; /* Approximate GPU memory */
    bool possibly_dirty;
    int frame_time;
};

/*
 * Signed channels hold two's complement, so filtering between -1 (0xff) and 0
 * as it is would pass through 0x7f and 0x80, the largest values there are.
 * Games use such textures for ripples: that gave Halo 2's water outlines where
 * they change sign. The hardware filters them as signed values. Flipping the
 * sign bit makes them value + 128, which any filter handles; the pixel shader
 * takes the 128 off again (PshState.offset_tex).
 *
 * Returns which components (bits 0-3: RGBA) of the Metal texture to flip, and
 * which channels the shader then reads that way.
 */
static unsigned int signed_components(unsigned int color_format,
                                      uint32_t filter, uint8_t *channels)
{
    const Format *format = &formats[color_format];
    unsigned int is_signed = pgraph_glsl_signed_channels(filter);
    unsigned int flip = 0;

    *channels = 0;
    if (!is_signed) {
        return 0;
    }
    switch (format->format) {
    case MTL_TEX_BGRA8:
    case MTL_TEX_RGBA8:
    case MTL_TEX_R8:
    case MTL_TEX_RG8:
        break;
    default:
        return 0; /* Not in bytes: read as unsigned, as before */
    }

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 4; i++) {
            unsigned int from;
            switch (format->swizzle[i]) {
            case MTL_SWIZZLE_IDENTITY:
                from = i;
                break;
            case MTL_SWIZZLE_R:
                from = 0;
                break;
            case MTL_SWIZZLE_G:
                from = 1;
                break;
            case MTL_SWIZZLE_B:
                from = 2;
                break;
            case MTL_SWIZZLE_A:
                from = 3;
                break;
            default:
                continue; /* Constant */
            }
            if (pass == 0 && (is_signed & (1 << i))) {
                flip |= 1 << from;
            } else if (pass == 1 && (flip & (1 << from))) {
                *channels |= 1 << i;
            }
        }
    }
    return flip;
}

void pgraph_mtl_find_signed_textures(PGRAPHState *pg)
{
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        uint32_t filter = pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4);

        pg->offset_tex[i] = 0;
        if (!pgraph_glsl_signed_channels(filter) ||
            !pgraph_is_texture_stage_active(pg, i) ||
            !pgraph_is_texture_enabled(pg, i)) {
            continue;
        }
        unsigned int color_format =
            GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_TEXFMT0 + i * 4),
                     NV_PGRAPH_TEXFMT0_COLOR);
        if (color_format < ARRAY_SIZE(formats)) {
            signed_components(color_format, filter, &pg->offset_tex[i]);
        }
    }
}

static bool samples_border(PGRAPHState *pg, int i, unsigned int dimensionality)
{
    uint32_t address = pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4);

    return GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRU) ==
               NV_PGRAPH_TEXADDRESS0_ADDRU_BORDER ||
           GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRV) ==
               NV_PGRAPH_TEXADDRESS0_ADDRU_BORDER ||
           (dimensionality > 2 &&
            GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRP) ==
                NV_PGRAPH_TEXADDRESS0_ADDRU_BORDER);
}

/* Metal offers only the first three border colors */
enum { BORDER_TRANSPARENT, BORDER_BLACK, BORDER_WHITE, BORDER_OTHER };

static int border_color(PGRAPHState *pg, int i)
{
    float c[4];

    pgraph_glsl_get_border_color(pg, i, c);
    if (c[0] == c[1] && c[1] == c[2]) {
        if (c[0] == 0.0f && c[3] == 0.0f) {
            return BORDER_TRANSPARENT;
        }
        if (c[0] == 0.0f && c[3] == 1.0f) {
            return BORDER_BLACK;
        }
        if (c[0] == 1.0f && c[3] == 1.0f) {
            return BORDER_WHITE;
        }
    }
    return BORDER_OTHER;
}

/*
 * Other colors used to become white: the area around the pulse of Halo's
 * motion tracker lit up, a rectangle around a round image.
 */
void pgraph_mtl_find_border_colors(PGRAPHState *pg)
{
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        uint32_t format = pgraph_reg_r(pg, NV_PGRAPH_TEXFMT0 + i * 4);
        unsigned int color_format = GET_MASK(format, NV_PGRAPH_TEXFMT0_COLOR);
        unsigned int dimensionality =
            GET_MASK(format, NV_PGRAPH_TEXFMT0_DIMENSIONALITY);

        /* Depth is compared in the shader, and cube maps have no border */
        pg->blend_border[i] =
            samples_border(pg, i, dimensionality) &&
            pgraph_is_texture_stage_active(pg, i) &&
            pgraph_is_texture_enabled(pg, i) &&
            GET_MASK(format, NV_PGRAPH_TEXFMT0_BORDER_SOURCE) ==
                NV_PGRAPH_TEXFMT0_BORDER_SOURCE_COLOR &&
            !GET_MASK(format, NV_PGRAPH_TEXFMT0_CUBEMAPENABLE) &&
            color_format < ARRAY_SIZE(formats) &&
            formats[color_format].format != MTL_TEX_R32_UINT &&
            !kelvin_color_format_info_map[color_format].depth &&
            border_color(pg, i) == BORDER_OTHER;
    }
}

/* Flip the sign bit of some components of 8-bit pixels */
static void flip_signs(uint8_t *pixels, MtlTexFormat format, unsigned int flip,
                       size_t size)
{
    uint8_t mask[4] = { 0 };
    unsigned int bpp = format == MTL_TEX_R8 ? 1 : format == MTL_TEX_RG8 ? 2 : 4;

    for (int i = 0; i < 4; i++) {
        if (flip & (1 << i)) {
            /* BGRA8 has blue first */
            mask[format == MTL_TEX_BGRA8 && i != 3 ? 2 - i : i] = 0x80;
        }
    }
    for (size_t i = 0; i < size; i++) {
        pixels[i] ^= mask[i % bpp];
    }
}

static guint key_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(TextureKey));
}

static gboolean key_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(TextureKey));
}

static void destroy_entry(gpointer value)
{
    MtlCachedTexture *entry = value;

    mtl_texture_destroy(entry->texture);
    g_free(entry);
}

static guint sampler_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(MtlSamplerDesc));
}

static gboolean sampler_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(MtlSamplerDesc));
}

static void destroy_sampler(gpointer sampler)
{
    mtl_sampler_destroy(sampler);
}

static void clear_slot(MtlTextureSlot *slot)
{
    mtl_texture_destroy(slot->view);
    mtl_image_destroy(slot->copy);
    memset(slot, 0, sizeof(*slot));
}

static void drop_textures(PGRAPHMtlState *r)
{
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        clear_slot(&r->texture_slots[i]);
    }
    g_hash_table_remove_all(r->textures);
    r->texture_bytes = 0;
}

void pgraph_mtl_init_textures(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    /* The key is the one held inside the entry */
    r->textures = g_hash_table_new_full(key_hash, key_equal, NULL,
                                        destroy_entry);
    r->samplers = g_hash_table_new_full(sampler_hash, sampler_equal, g_free,
                                        destroy_sampler);
}

void pgraph_mtl_finalize_textures(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    drop_textures(r);
    g_hash_table_destroy(r->textures);
    g_hash_table_destroy(r->samplers);
}

static gboolean entry_expired(gpointer key, gpointer value, gpointer opaque)
{
    PGRAPHState *pg = opaque;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    MtlCachedTexture *entry = value;

    if ((int)(pg->frame_time - entry->frame_time) < MAX_TEXTURE_FRAME_AGE) {
        return false;
    }
    r->texture_bytes -= entry->bytes;
    return true;
}

/* Called between frames. */
void pgraph_mtl_expire_textures(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (r->texture_bytes > MAX_TEXTURE_BYTES) {
        drop_textures(r);
        return;
    }
    if (g_hash_table_foreach_remove(r->textures, entry_expired, pg)) {
        /* A slot may point at a removed entry */
        for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
            r->texture_slots[i].valid = false;
        }
    }
}

static unsigned int block_size(unsigned int color_format)
{
    return color_format == NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT1_A1R5G5B5 ? 8 :
                                                                           16;
}

/* Sizes of the stored data, which a border makes larger than the texture */
typedef struct Extent {
    unsigned int width, height, depth;
} Extent;

static Extent stored_extent(const TextureShape *s, bool linear)
{
    Extent e = { s->width, s->height, s->dimensionality == 3 ? s->depth : 1 };

    if (!linear && s->border) {
        e.width = MAX(16, e.width * 2);
        e.height = MAX(16, e.height * 2);
        if (s->dimensionality == 3) {
            e.depth = MAX(16, s->depth * 2);
        }
    }
    return e;
}

static size_t level_size(const TextureShape *s, unsigned int width,
                         unsigned int height, unsigned int depth,
                         bool compressed)
{
    if (compressed) {
        return (size_t)((width + 3) / 4) * ((height + 3) / 4) *
               block_size(s->color_format) * depth;
    }
    return (size_t)width * height * depth *
           kelvin_color_format_info_map[s->color_format].bytes_per_pixel;
}

/* Bytes between cube faces */
static size_t face_size(const TextureShape *s, bool compressed)
{
    Extent e = stored_extent(s, false);
    unsigned int w = e.width, h = e.height;
    size_t length = 0;

    for (unsigned int level = 0; level < s->levels; level++) {
        if (compressed) {
            length += (size_t)(w / 4) * (h / 4) * block_size(s->color_format);
        } else {
            length += level_size(s, w, h, 1, false);
        }
        w /= 2;
        h /= 2;
    }
    return ROUND_UP(length, NV2A_CUBEMAP_FACE_ALIGNMENT);
}

/* How much video memory decoding will read, or 0 if it cannot be decoded. */
static size_t data_length(const TextureShape *s, bool compressed)
{
    bool linear = kelvin_color_format_info_map[s->color_format].linear;
    unsigned int bpp =
        kelvin_color_format_info_map[s->color_format].bytes_per_pixel;
    Extent e = stored_extent(s, linear);

    if (!e.width || !e.height || !e.depth || e.width > MAX_TEXTURE_SIZE ||
        e.height > MAX_TEXTURE_SIZE || e.depth > 512 || !s->levels ||
        s->levels > MAX_LEVELS) {
        return 0;
    }

    if (linear) {
        if (s->pitch < s->width * bpp || s->pitch % bpp) {
            return 0;
        }
        return (size_t)s->pitch * (s->height - 1) + (size_t)s->width * bpp;
    }

    size_t length = 0;
    unsigned int w = e.width, h = e.height, depth = e.depth;
    for (unsigned int level = 0; level < s->levels; level++) {
        w = MAX(w, 1);
        h = MAX(h, 1);
        depth = MAX(depth, 1);
        length += level_size(s, w, h, depth, compressed);
        w /= 2;
        h /= 2;
        depth /= 2;
    }
    if (s->cubemap) {
        length = face_size(s, compressed) * 5 + length;
    }
    return length;
}

static void expand_a4r4g4b4(uint32_t *dst, const uint8_t *src, size_t pixels)
{
    for (size_t i = 0; i < pixels; i++) {
        uint16_t p = lduw_le_p(src + i * 2);
        dst[i] = ((p >> 12) & 0xF) * 0x11u << 24 |
                 ((p >> 8) & 0xF) * 0x11u << 16 |
                 ((p >> 4) & 0xF) * 0x11u << 8 |
                 (p & 0xF) * 0x11u;
    }
}

/*
 * Convert one level of unpacked guest pixels. Returns NULL if the pixels can
 * be used as they are.
 */
static uint8_t *convert_pixels(const TextureShape *s, const Format *format,
                               const uint8_t *pixels, const uint8_t *palette,
                               unsigned int width, unsigned int height,
                               unsigned int depth, unsigned int pitch,
                               unsigned int *out_bpp)
{
    switch (format->conversion) {
    case CONVERT_SHARED:
        *out_bpp = 4;
        return pgraph_convert_texture_data(*s, pixels, palette, width, height,
                                           depth, pitch, pitch * height, NULL);
    case CONVERT_A4R4G4B4: {
        uint32_t *out = g_malloc_n((size_t)width * height * depth, 4);
        for (size_t row = 0; row < (size_t)height * depth; row++) {
            expand_a4r4g4b4(out + row * width, pixels + row * pitch, width);
        }
        *out_bpp = 4;
        return (uint8_t *)out;
    }
    default:
        return NULL;
    }
}

static enum S3TC_DECOMPRESS_FORMAT s3tc_format(unsigned int color_format)
{
    switch (color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT1_A1R5G5B5:
        return S3TC_DECOMPRESS_FORMAT_DXT1;
    case NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT23_A8R8G8B8:
        return S3TC_DECOMPRESS_FORMAT_DXT3;
    default:
        return S3TC_DECOMPRESS_FORMAT_DXT5;
    }
}

/*
 * Decode guest data into a new Metal texture. A new one is made for every
 * change, since queued draws may still be reading the old one.
 */
static MtlTexture *decode_texture(NV2AState *d, const TextureKey *key,
                                  size_t *bytes)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    const TextureShape *s = &key->shape;
    const Format *format = &formats[s->color_format];
    BasicColorFormatInfo basic = kelvin_color_format_info_map[s->color_format];
    bool compressed = format->conversion == CONVERT_DXT;
    /* Metal takes compressed blocks directly for 2D and cube textures */
    bool use_blocks = compressed && s->dimensionality == 2 &&
                      mtl_backend_supports_bc(r->backend);
    const uint8_t *base = d->vram_ptr + key->addr;
    const uint8_t *palette = d->vram_ptr + key->palette_addr;
    Extent e = stored_extent(s, basic.linear);

    MtlTextureDesc desc = {
        .type = s->cubemap ? MTL_TEXTURE_CUBE :
                s->dimensionality == 3 ? MTL_TEXTURE_3D : MTL_TEXTURE_2D,
        /* Cube borders cannot be addressed and are dropped */
        .width = s->cubemap ? s->width : e.width,
        .height = s->cubemap ? s->height : e.height,
        .depth = e.depth,
        .levels = basic.linear ? 1 : s->levels,
        .format = compressed && !use_blocks ? MTL_TEX_RGBA8 : format->format,
    };
    memcpy(desc.swizzle, format->swizzle, sizeof(desc.swizzle));

    /* Metal rejects more levels than the size allows */
    unsigned int max_levels = 1;
    while ((MAX(MAX(desc.width, desc.height), desc.depth) >> max_levels) &&
           max_levels < desc.levels) {
        max_levels++;
    }
    desc.levels = max_levels;

    MtlTexture *texture = mtl_texture_create(r->backend, &desc);
    if (!texture) {
        return NULL;
    }
    *bytes = 0;

    if (basic.linear) {
        unsigned int bpp = basic.bytes_per_pixel;
        uint8_t *converted = convert_pixels(s, format, base, palette,
                                            s->width, s->height, 1, s->pitch,
                                            &bpp);
        size_t row = converted ? (size_t)s->width * bpp : s->pitch;
        if (key->flip) {
            size_t size = converted ? row * s->height : key->length;
            if (!converted) {
                converted = g_memdup2(base, size);
            }
            flip_signs(converted, format->format, key->flip, size);
        }
        mtl_texture_write(texture, 0, 0, converted ? converted : base,
                          s->width, s->height, 1, row, row * s->height);
        *bytes = (size_t)s->width * s->height * bpp;
        g_free(converted);
        return texture;
    }

    unsigned int faces = s->cubemap ? 6 : 1;
    size_t stride = s->cubemap ? face_size(s, compressed) : 0;

    for (unsigned int face = 0; face < faces; face++) {
        const uint8_t *data = base + face * stride;
        unsigned int w = e.width, h = e.height, depth = e.depth;

        for (unsigned int level = 0; level < desc.levels; level++) {
            w = MAX(w, 1);
            h = MAX(h, 1);
            depth = MAX(depth, 1);

            unsigned int out_w = MIN(w, MAX(desc.width >> level, 1));
            unsigned int out_h = MIN(h, MAX(desc.height >> level, 1));

            if (use_blocks) {
                size_t row = (size_t)((w + 3) / 4) *
                             block_size(s->color_format);
                mtl_texture_write(texture, level, face, data, out_w, out_h, 1,
                                  row, row * ((h + 3) / 4));
                *bytes += level_size(s, w, h, 1, true);
            } else if (compressed) {
                uint8_t *pixels =
                    s->dimensionality == 3 ?
                        s3tc_decompress_3d(s3tc_format(s->color_format), data,
                                           w, h, depth) :
                        s3tc_decompress_2d(s3tc_format(s->color_format), data,
                                           w, h);
                size_t row = (size_t)w * 4;
                mtl_texture_write(texture, level, face, pixels, out_w, out_h,
                                  depth, row, row * h);
                *bytes += row * h * depth;
                g_free(pixels);
            } else {
                unsigned int bpp = basic.bytes_per_pixel;
                unsigned int pitch = w * bpp;
                uint8_t *unswizzled = g_malloc((size_t)pitch * h * depth);
                unswizzle_box(data, w, h, depth, unswizzled, pitch, pitch * h,
                              bpp);

                uint8_t *converted = convert_pixels(s, format, unswizzled,
                                                    palette, w, h, depth,
                                                    pitch, &bpp);
                size_t row = (size_t)w * bpp;
                if (key->flip) {
                    flip_signs(converted ? converted : unswizzled,
                               format->format, key->flip, row * h * depth);
                }
                mtl_texture_write(texture, level, face,
                                  converted ? converted : unswizzled, out_w,
                                  out_h, depth, row, row * h);
                *bytes += row * h * depth;
                g_free(converted);
                g_free(unswizzled);
            }

            data += level_size(s, w, h, depth, compressed);
            w /= 2;
            h /= 2;
            depth /= 2;
        }
    }
    return texture;
}

static bool test_and_clear_dirty(NV2AState *d, hwaddr addr, size_t length)
{
    hwaddr start = addr & TARGET_PAGE_MASK;
    hwaddr end = MIN(TARGET_PAGE_ALIGN(addr + length),
                     memory_region_size(d->vram));

    return memory_region_test_and_clear_dirty(d->vram, start, end - start,
                                              DIRTY_MEMORY_NV2A_TEX);
}

static bool ranges_touch(uint64_t a, uint64_t a_len, uint64_t b,
                         uint64_t b_len)
{
    /* Dirty bits are per page */
    return a_len && b_len &&
           (a & TARGET_PAGE_MASK) < TARGET_PAGE_ALIGN(b + b_len) &&
           (b & TARGET_PAGE_MASK) < TARGET_PAGE_ALIGN(a + a_len);
}

/*
 * Clearing a page's dirty bit hides the change from other textures on that
 * page, so tell all of them now.
 */
static void check_memory(NV2AState *d, hwaddr addr, size_t length)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;

    if (!length || !test_and_clear_dirty(d, addr, length)) {
        return;
    }

    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, r->textures);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        MtlCachedTexture *entry = value;
        const TextureKey *key = &entry->key;
        if (ranges_touch(addr, length, key->addr, key->length) ||
            ranges_touch(addr, length, key->palette_addr,
                         key->palette_length)) {
            entry->possibly_dirty = true;
        }
    }
}

static uint64_t content_hash(NV2AState *d, const TextureKey *key)
{
    uint64_t hash = fast_hash(d->vram_ptr + key->addr, key->length);

    if (key->palette_length) {
        hash ^= fast_hash(d->vram_ptr + key->palette_addr,
                          key->palette_length);
    }
    return hash;
}

static MtlCachedTexture *cached_texture(NV2AState *d, const TextureKey *key)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    check_memory(d, key->addr, key->length);
    check_memory(d, key->palette_addr, key->palette_length);

    MtlCachedTexture *entry = g_hash_table_lookup(r->textures, key);
    if (entry && !entry->possibly_dirty) {
        entry->frame_time = pg->frame_time;
        return entry;
    }

    uint64_t hash = content_hash(d, key);
    if (entry && entry->hash == hash) {
        entry->possibly_dirty = false;
        entry->frame_time = pg->frame_time;
        return entry;
    }

    int64_t start = g_get_monotonic_time();
    size_t bytes = 0;
    MtlTexture *texture = decode_texture(d, key, &bytes);
    r->stats.texture_us += g_get_monotonic_time() - start;
    if (!texture) {
        return NULL;
    }
    r->stats.texture_uploads++;
    r->stats.texture_upload_bytes += bytes;

    if (entry) {
        mtl_texture_destroy(entry->texture);
        r->texture_bytes -= entry->bytes;
    } else {
        entry = g_new0(MtlCachedTexture, 1);
        memcpy(&entry->key, key, sizeof(*key));
        g_hash_table_insert(r->textures, &entry->key, entry);
    }
    entry->texture = texture;
    memset(entry->composite_seq, 0, sizeof(entry->composite_seq));
    entry->bytes = bytes;
    entry->hash = hash;
    entry->possibly_dirty = false;
    entry->frame_time = pg->frame_time;
    r->texture_bytes += bytes;
    return entry;
}

/* Whether a render target's pixels can be sampled as this texture */
static bool surface_matches(const MtlSurface *surface, const TextureShape *s,
                            uint8_t swizzle[4])
{
    bool linear = kelvin_color_format_info_map[s->color_format].linear;

    /* The texture and the target must lay out memory the same way */
    if (s->cubemap || s->dimensionality != 2 ||
        surface->swizzled == linear ||
        (linear ? surface->pitch != s->pitch : s->border != 0) ||
        surface->width != s->width || surface->height != s->height) {
        return false;
    }

    const Format *format = &formats[s->color_format];
    bool match;
    switch (surface->format) {
    case MTL_IMAGE_BGRA8:
        match = format->format == MTL_TEX_BGRA8 &&
                format->conversion == CONVERT_NONE;
        break;
    case MTL_IMAGE_B5G6R5:
        match = format->format == MTL_TEX_B5G6R5;
        break;
    case MTL_IMAGE_BGR5A1:
        match = format->format == MTL_TEX_BGR5A1;
        break;
    default:
        match = false;
    }
    if (match) {
        memcpy(swizzle, format->swizzle, 4);
    }
    return match;
}

static bool mip_targets_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_GPU_MIP_TARGETS");
        cached = !(v && v[0] == '0');
    }
    return cached;
}

/*
 * Games such as Halo render each level of a mipmapped texture as its own
 * swizzled render target (128x128, 64x64, ...) and then sample the whole
 * chain. Find the levels that are render targets, laid out where the texture
 * expects them. Returns true if there is at least one.
 */
static bool find_level_targets(PGRAPHMtlState *r, const TextureShape *s,
                               hwaddr addr, MtlTextureSlot *slot)
{
    const Format *format = &formats[s->color_format];
    BasicColorFormatInfo basic = kelvin_color_format_info_map[s->color_format];

    slot->composite_levels = 0;
    if (!mip_targets_enabled() || s->cubemap || s->dimensionality != 2 ||
        basic.linear || s->levels < 2 || s->border ||
        format->conversion != CONVERT_NONE) {
        return false;
    }

    /* As many levels as the texture gets (see decode_texture) */
    unsigned int levels = MIN(s->levels, MTL_COMPOSITE_LEVELS);
    unsigned int max_levels = 1;
    while ((MAX(s->width, s->height) >> max_levels) && max_levels < levels) {
        max_levels++;
    }
    levels = max_levels;

    bool any = false;
    hwaddr level_addr = addr;
    unsigned int w = s->width, h = s->height;
    for (unsigned int level = 0; level < levels; level++) {
        w = MAX(w, 1);
        h = MAX(h, 1);

        TextureShape level_shape = *s;
        level_shape.width = w;
        level_shape.height = h;
        level_shape.levels = 1;

        MtlSurface *match = NULL, *surface;
        uint8_t swizzle[4];
        QTAILQ_FOREACH(surface, &r->surfaces, entry) {
            if (surface->vram_addr == level_addr &&
                surface_matches(surface, &level_shape, swizzle)) {
                match = surface;
                break;
            }
        }
        slot->composite[level] = match;
        any |= match != NULL;

        level_addr += level_size(s, w, h, 1, false);
        w /= 2;
        h /= 2;
    }
    slot->composite_levels = any ? levels : 0;
    return any;
}

/* The texture for a stage that reads video memory, with any mip levels that
 * are render targets copied in on the GPU */
static MtlTexture *entry_texture(NV2AState *d, MtlTextureSlot *slot)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlCachedTexture *entry = slot->entry;

    for (unsigned int level = 0; level < slot->composite_levels; level++) {
        MtlSurface *surface = slot->composite[level];

        if (!surface) {
            continue;
        }
        surface->frame_time = d->pgraph.frame_time;
        if (entry->composite_seq[level] == surface->write_seq) {
            continue;
        }
        pgraph_mtl_surface_upload_if_pending(d, surface);
        if (mtl_texture_copy_from_image(r->backend, entry->texture, level,
                                        surface->image, slot->sign_flip)) {
            entry->composite_seq[level] = surface->write_seq;
            r->stats.composite_copies++;
        }
    }
    return entry->texture;
}

/* Work out what a texture stage reads. Leaves the slot empty if unsupported. */
/*
 * Whether a texture reads a depth buffer as 32-bit color, as games do for fog
 * and similar full screen effects
 */
/*
 * How a texture can read a depth buffer straight from the GPU: as the bytes of
 * its Z24S8 words, or (shadow maps) as the words in the depth formats, packed
 * in the buffer's own encoding (fixed or float) as video memory would hold
 * them. -1 if it cannot; it is then read through video memory.
 */
static int depth_pack_for(const MtlDepthSurface *depth, const TextureShape *s,
                          uint8_t swizzle[4])
{
    if (s->cubemap || s->dimensionality != 2 || s->levels != 1 ||
        s->width != depth->width || s->height != depth->height) {
        return -1;
    }

    int pack;
    switch (s->color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X8R8G8B8:
        pack = depth->z24s8 && s->pitch == depth->width * 4 ?
                   MTL_DEPTH_PACK_BYTES : -1;
        break;
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_X8_Y24_FIXED:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_X8_Y24_FLOAT:
        pack = depth->z24s8 && s->pitch == depth->width * 4 ?
                   MTL_DEPTH_PACK_WORDS : -1;
        break;
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_Y16_FIXED:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_Y16_FLOAT:
        pack = !depth->z24s8 && s->pitch == depth->width * 2 ?
                   MTL_DEPTH_PACK_FIXED16 : -1;
        break;
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_DEPTH_Y16_FIXED:
        /* Swizzled: there is no pitch to check */
        pack = !depth->z24s8 ? MTL_DEPTH_PACK_FIXED16 : -1;
        break;
    default:
        pack = -1;
        break;
    }
    if (pack >= 0) {
        memcpy(swizzle, formats[s->color_format].swizzle, 4);
    }
    return pack;
}

static void look_up(NV2AState *d, int i, MtlTextureSlot *slot)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    size_t vram_size = memory_region_size(d->vram);

    /* A view is only good for the surface it was made from */
    mtl_texture_destroy(slot->view);
    slot->view = NULL;
    slot->entry = NULL;
    slot->surface = NULL;
    slot->composite_levels = 0;
    slot->depth = NULL;
    slot->target_half_scale = 0;
    slot->aliased = false;
    slot->length = 0;
    slot->sign_flip = 0;
    slot->kind = MTL_SAMPLER_NONE;

    TextureShape s = pgraph_get_texture_shape(pg, i);
    const Format *format = &formats[s.color_format];
    BasicColorFormatInfo basic = kelvin_color_format_info_map[s.color_format];
    slot->shape = s;

    if (!format->supported || s.dimensionality < 2 || s.dimensionality > 3 ||
        (basic.linear && (s.dimensionality != 2 || s.cubemap)) ||
        (s.cubemap && s.dimensionality != 2) ||
        (s.color_format == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_R6G5B5 &&
         s.dimensionality == 3)) {
        r->stats.unsupported_textures++;
        return;
    }

    hwaddr addr = pgraph_get_texture_phys_addr(pg, i);
    size_t length = data_length(&s, format->conversion == CONVERT_DXT);
    if (!length || addr >= vram_size || length > vram_size - addr) {
        r->stats.unsupported_textures++;
        return;
    }

    MtlSamplerKind kind =
        s.cubemap ? MTL_SAMPLER_CUBE :
        s.dimensionality == 3 ? MTL_SAMPLER_3D :
        format->format == MTL_TEX_R32_UINT ? MTL_SAMPLER_2D_UINT :
                                             MTL_SAMPLER_2D;
    slot->addr = addr;
    slot->length = length;

    uint32_t signs = pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4);
    if (pgraph_glsl_signed_channels(signs)) {
        uint8_t channels;
        slot->sign_flip = signed_components(s.color_format, signs, &channels);
        pgraph_mtl_note(r,
                        "signed texture %ux%u format 0x%x levels %u, "
                        "channels %x%s",
                        s.width, s.height, s.color_format, s.levels,
                        pgraph_glsl_signed_channels(signs),
                        slot->sign_flip ? "" : ": read as unsigned");
    }

    uint8_t swizzle[4];
    MtlSurface *surface = pgraph_mtl_surface_get(d, addr);
    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (depth->vram_addr == addr) {
            break;
        }
    }
    slot->aliased = depth != NULL;
    bool depth_newer = false;

    /* Of a color and a depth buffer at one address, the newer one counts */
    if (depth && (!surface || depth->write_seq > surface->write_seq)) {
        int pack = depth_pack_for(depth, &s, swizzle);
        if (pack >= 0) {
            if (pack != MTL_DEPTH_PACK_BYTES) {
                pgraph_mtl_note_shadow_map(r, addr);
                uint32_t filter =
                    pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4);
                pgraph_mtl_note(
                    r, "shadow map %08x %ux%u format 0x%x %s, filter min %u "
                    "mag %u, depth func %u", (unsigned)addr, s.width,
                    s.height, s.color_format, depth->z24s8 ? "Z24S8" : "Z16",
                    GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MIN),
                    GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MAG),
                    GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_SHADOWCTL),
                             NV_PGRAPH_SHADOWCTL_SHADOW_ZFUNC));
            }
            slot->depth = depth;
            slot->target_half_scale = mtl_image_half_scale(depth->image);
            slot->depth_pack = pack;
            memcpy(slot->swizzle, swizzle, sizeof(slot->swizzle));
            slot->kind = kind;
            return;
        }
        r->stats.depth_textures++;
        pgraph_mtl_note(r, "texture %08x %ux%u format 0x%x pitch %u "
                        "levels %u reads depth buffer %ux%u pitch %u %s%s%s",
                        (unsigned)addr, s.width, s.height, s.color_format,
                        s.pitch, s.levels, depth->width, depth->height,
                        depth->pitch, depth->z24s8 ? "Z24S8" : "Z16",
                        depth->float_depth ? " float" : "",
                        r->depth_writeback ? " through memory" :
                                             ": not supported");
        if (!r->depth_writeback) {
            if (!surface) {
                return; /* Video memory does not hold what was drawn */
            }
        } else {
            /*
             * Read video memory, where the depth buffer lands after any older
             * color target sharing it. The color target is older: not used.
             */
            surface = NULL;
            depth_newer = true;
        }
    }

    if (surface && s.levels == 1 && surface_matches(surface, &s, swizzle)) {
        slot->surface = surface;
        slot->target_half_scale = mtl_image_half_scale(surface->image);
        memcpy(slot->swizzle, swizzle, sizeof(slot->swizzle));
        slot->kind = kind;
        return;
    }

    MtlSurface *other;
    QTAILQ_FOREACH(other, &r->surfaces, entry) {
        if (other->vram_addr < addr + length &&
            addr < other->vram_addr + other->size) {
            pgraph_mtl_note(r, "texture %08x %ux%u format 0x%x pitch %u reads "
                            "target %08x %ux%u pitch %u%s through memory",
                            (unsigned)addr, s.width, s.height, s.color_format,
                            s.pitch, (unsigned)other->vram_addr, other->width,
                            other->height, other->pitch,
                            other->swizzled ? " swizzled" : "");
        }
    }

    /*
     * Write back any render target that this texture reads, except mip
     * levels that are render targets themselves: those are copied on the GPU.
     */
    if (!depth_newer && find_level_targets(r, &s, addr, slot)) {
        r->stats.composite_textures++;
        pgraph_mtl_download_surfaces_in_range_except(
            d, addr, length, slot->composite, slot->composite_levels);
    } else {
        pgraph_mtl_download_surfaces_in_range(d, addr, length);
    }

    TextureKey key;
    memset(&key, 0, sizeof(key));
    /* Field by field, so that padding stays zero */
    key.shape.cubemap = s.cubemap;
    key.shape.dimensionality = s.dimensionality;
    key.shape.color_format = s.color_format;
    key.shape.levels = s.levels;
    key.shape.width = s.width;
    key.shape.height = s.height;
    key.shape.depth = s.depth;
    key.shape.border = s.border;
    key.shape.min_mipmap_level = s.min_mipmap_level;
    key.shape.max_mipmap_level = s.max_mipmap_level;
    key.shape.pitch = s.pitch;
    key.addr = addr;
    key.length = length;
    key.flip = slot->sign_flip;
    if (s.color_format == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_I8_A8R8G8B8) {
        size_t palette_length;
        key.palette_addr = pgraph_get_texture_palette_phys_addr_length(
            pg, i, &palette_length);
        key.palette_length = palette_length;
        if (key.palette_addr + 1024 > vram_size) {
            r->stats.unsupported_textures++;
            return;
        }
        pgraph_mtl_download_surfaces_in_range(d, key.palette_addr,
                                              palette_length);
    }

    slot->entry = cached_texture(d, &key);
    if (slot->entry) {
        slot->kind = kind;
    }
}

/*
 * Register encodings: 1 wrap, 2 mirror, 3 clamp to edge, 4 border, 5 clamp.
 * border is one of the colors Metal has.
 */
static MtlSampler *sampler_for(PGRAPHState *pg, int i, const TextureShape *s,
                               int border)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    uint32_t filter = pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4);
    uint32_t address = pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4);
    uint32_t control = pgraph_reg_r(pg, NV_PGRAPH_TEXCTL0_0 + i * 4);
    bool linear = kelvin_color_format_info_map[s->color_format].linear;
    bool integer = formats[s->color_format].format == MTL_TEX_R32_UINT;

    unsigned int min = GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MIN);
    unsigned int mag = GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MAG);

    MtlSamplerDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.min_linear = !integer && (min == 2 || min == 4 || min >= 6);
    desc.mag_linear = !integer && (mag == 2 || mag == 4);

    /* 1, 2 and 7 sample only the base level */
    bool mipmaps = !linear && s->levels > 1 && min >= 3 && min <= 6;
    if (mipmaps) {
        desc.mip = !integer && (min == 5 || min == 6) ? 2 : 1;
        desc.lod_min = MIN(s->min_mipmap_level, s->levels - 1);
        desc.lod_max = MAX(MIN(s->max_mipmap_level, s->levels - 1),
                           desc.lod_min);
    }

    desc.address_u = GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRU);
    desc.address_v = GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRV);
    desc.address_w = s->dimensionality > 2 ?
                         GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRP) : 3;
    desc.anisotropy = MIN(
        1u << GET_MASK(control, NV_PGRAPH_TEXCTL0_0_MAX_ANISOTROPY), 16u);
    desc.border = integer ? BORDER_TRANSPARENT : border;

    MtlSampler *sampler = g_hash_table_lookup(r->samplers, &desc);
    if (!sampler) {
        sampler = mtl_sampler_create(r->backend, &desc);
        if (sampler) {
            g_hash_table_insert(r->samplers,
                                g_memdup2(&desc, sizeof(desc)), sampler);
        }
    }
    return sampler;
}

static bool drawn_surface_overlaps(PGRAPHMtlState *r, hwaddr addr,
                                   size_t length)
{
    MtlSurface *surface;

    QTAILQ_FOREACH(surface, &r->surfaces, entry) {
        if (surface->draw_dirty && surface->vram_addr < addr + length &&
            addr < surface->vram_addr + surface->size) {
            return true;
        }
    }
    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        if (depth->draw_dirty && depth->vram_addr < addr + length &&
            addr < depth->vram_addr + depth->size) {
            return true;
        }
    }
    return false;
}

/* The image to sample for a stage that reads a render target */
static MtlTexture *surface_texture(NV2AState *d, MtlTextureSlot *slot,
                                   const MtlSurface *target)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlSurface *surface = slot->surface;

    if (surface->upload_pending) {
        slot->copy_of = NULL;
    }
    pgraph_mtl_surface_upload_if_pending(d, surface);
    surface->frame_time = d->pgraph.frame_time;
    r->stats.surface_textures++;

    if (surface != target && !slot->sign_flip) {
        if (!slot->view || slot->view_of_copy) {
            mtl_texture_destroy(slot->view);
            slot->view = mtl_texture_from_image(r->backend, surface->image,
                                                slot->swizzle);
            slot->view_of_copy = false;
        }
        return slot->view;
    }

    /*
     * Metal cannot sample the image being drawn to, so sample a copy. Signed
     * textures need one with their signs flipped.
     */
    if (!slot->copy ||
        mtl_image_half_scale(slot->copy) !=
            mtl_image_half_scale(surface->image) ||
        slot->copy_width != surface->width ||
        slot->copy_height != surface->height ||
        slot->copy_format != surface->format) {
        mtl_texture_destroy(slot->view);
        slot->view = NULL;
        mtl_image_destroy(slot->copy);
        slot->copy = mtl_target_create_scaled(
            r->backend, surface->format, surface->width, surface->height,
            mtl_image_half_scale(surface->image));
        slot->copy_width = surface->width;
        slot->copy_height = surface->height;
        slot->copy_format = surface->format;
        slot->copy_of = NULL;
    }
    if (!slot->copy) {
        return NULL;
    }
    if (surface == target || slot->copy_of != surface ||
        slot->copy_seq != surface->write_seq ||
        slot->copy_flip != slot->sign_flip) {
        mtl_image_copy(r->backend, slot->copy, surface->image,
                       slot->sign_flip);
        r->stats.surface_copies++;
        slot->copy_of = surface;
        slot->copy_seq = surface->write_seq;
        slot->copy_flip = slot->sign_flip;
    }

    if (!slot->view || !slot->view_of_copy) {
        mtl_texture_destroy(slot->view);
        slot->view = mtl_texture_from_image(r->backend, slot->copy,
                                            slot->swizzle);
        slot->view_of_copy = true;
    }
    return slot->view;
}

/* The image to sample for a stage that reads a depth buffer */
static MtlTexture *depth_texture(NV2AState *d, MtlTextureSlot *slot)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlDepthSurface *depth = slot->depth;

    static const MtlImageFormat pack_formats[MTL_DEPTH_PACKS] = {
        [MTL_DEPTH_PACK_BYTES] = MTL_IMAGE_BGRA8,
        [MTL_DEPTH_PACK_WORDS] = MTL_IMAGE_R32_UINT,
        [MTL_DEPTH_PACK_FIXED16] = MTL_IMAGE_R16,
    };
    unsigned int pack = slot->depth_pack;

    depth->frame_time = d->pgraph.frame_time;
    if (!depth->packed[pack]) {
        depth->packed[pack] = mtl_target_create_scaled(
            r->backend, pack_formats[pack], depth->width, depth->height,
            mtl_image_half_scale(depth->image));
        if (!depth->packed[pack]) {
            return NULL;
        }
        depth->packed_seq[pack] = UINT64_MAX;
    }
    if (depth->packed_seq[pack] != depth->write_seq) {
        mtl_image_pack_depth(r->backend, depth->packed[pack], depth->image,
                             depth->float_depth, pgraph_mtl_w_scale(depth));
        depth->packed_seq[pack] = depth->write_seq;
        r->stats.depth_packs++;
    }
    if (!slot->view) {
        slot->view = mtl_texture_from_image(r->backend, depth->packed[pack],
                                            slot->swizzle);
        slot->view_of_copy = false;
    }
    return slot->view;
}

static bool slot_stale(PGRAPHState *pg, const MtlTextureSlot *slot, int i)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    if (!slot->valid || pg->texture_dirty[i] || slot->aliased ||
        slot->surface_generation != r->surface_generation ||
        slot->flip != r->guest_flips) {
        return true;
    }
    if (slot->surface) {
        return false;
    }
    return (slot->entry && slot->entry->possibly_dirty) ||
           (slot->length &&
            drawn_surface_overlaps(r, slot->addr, slot->length));
}

/*
 * Fill in the textures and samplers a draw uses. May wait for the GPU. Stages
 * left NULL are drawn with a stand-in.
 */
void pgraph_mtl_bind_textures(NV2AState *d, const MtlProgram *program,
                              const MtlSurface *target, MtlDraw *draw)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    const bool *blend_border = program->state.psh.blend_border;
    bool used[NV2A_MAX_TEXTURES];

    /*
     * Look everything up before taking any pointers: one stage's lookup can
     * replace the texture another stage uses.
     */
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        MtlTextureSlot *slot = &r->texture_slots[i];

        if (blend_border[i]) {
            draw->samplers[NV2A_MAX_TEXTURES + i] =
                program->psh->layout.samplers[i];
        }
        used[i] = program->psh->layout.samplers[i] != MTL_SAMPLER_NONE &&
                  pgraph_is_texture_enabled(pg, i);
        if (!used[i] || !slot_stale(pg, slot, i)) {
            continue;
        }
        unsigned int waits = r->stats.store_waits;
        look_up(d, i, slot);
        r->stats.texture_store_waits += r->stats.store_waits - waits;
        pg->texture_dirty[i] = false;
        slot->valid = true;
        slot->flip = r->guest_flips;
        slot->surface_generation = r->surface_generation;
    }

    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        MtlTextureSlot *slot = &r->texture_slots[i];

        if (!used[i]) {
            continue;
        }
        if (slot->kind != program->psh->layout.samplers[i]) {
            r->stats.missing_textures++;
            continue;
        }

        MtlTexture *texture =
            slot->depth ? depth_texture(d, slot) :
            slot->surface ? surface_texture(d, slot, target) :
                            entry_texture(d, slot);
        int border = !samples_border(pg, i, slot->shape.dimensionality) ||
                             blend_border[i] ?
                         BORDER_TRANSPARENT :
                         MIN(border_color(pg, i), BORDER_WHITE);
        MtlSampler *sampler = sampler_for(pg, i, &slot->shape, border);
        if (texture && sampler) {
            draw->textures[i] = texture;
            draw->texture_samplers[i] = sampler;
        }
        if (blend_border[i]) {
            draw->textures[NV2A_MAX_TEXTURES + i] = texture;
            draw->texture_samplers[NV2A_MAX_TEXTURES + i] =
                sampler_for(pg, i, &slot->shape, BORDER_WHITE);
        }
    }
}
