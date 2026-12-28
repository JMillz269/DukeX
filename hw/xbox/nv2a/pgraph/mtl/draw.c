/*
 * Geforce NV2A PGRAPH Metal Renderer: draws
 *
 * Follows the Vulkan renderer's handling of the four ways a guest can feed
 * vertices. All vertex data is copied when the draw is made, so the guest may
 * reuse its memory right away.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "qemu/fast-hash.h"

#define MAX_VERTICES (1 << 22)

/* Where one attribute's data comes from, starting at the lowest vertex used */
typedef struct Source {
    const uint8_t *data;
    size_t stride, element_size;
} Source;

typedef struct Draw {
    uint16_t buffers; /* Attributes read from vertex buffers */
    Source sources[MTL_NUM_ATTRIBUTES];
    uint8_t kind[MTL_NUM_ATTRIBUTES], count[MTL_NUM_ATTRIBUTES];

    /* Vertices min_vertex to min_vertex + num_vertices - 1 are used */
    uint32_t min_vertex, num_vertices;

    const uint32_t *indices; /* NULL to draw vertices in order */
    unsigned int num_indices;
} Draw;

static guint pipeline_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(MtlPipelineDesc));
}

static gboolean pipeline_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(MtlPipelineDesc));
}

static guint depth_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(MtlDepthDesc));
}

static gboolean depth_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(MtlDepthDesc));
}

static void destroy_pipeline(gpointer value)
{
    MtlPipelineSlot *slot = value;

    mtl_pipeline_destroy(slot->pipeline);
    g_free(slot);
}

static void destroy_depth_state(gpointer state)
{
    mtl_depth_state_destroy(state);
}

void pgraph_mtl_init_draw(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    /* A slot with a NULL pipeline records one that could not be built */
    r->pipelines = g_hash_table_new_full(pipeline_hash, pipeline_equal, g_free,
                                         destroy_pipeline);
    r->depth_states = g_hash_table_new_full(depth_hash, depth_equal, g_free,
                                            destroy_depth_state);
    pgraph_prim_rewrite_init(&r->rewrite_buf);
}

void pgraph_mtl_finalize_draw(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    g_hash_table_destroy(r->pipelines);
    g_hash_table_destroy(r->depth_states);
    pgraph_prim_rewrite_finalize(&r->rewrite_buf);
}

static PrimAssemblyState assembly_state(PGRAPHState *pg)
{
    uint32_t raster = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER);
    uint32_t control_3 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_3);

    return (PrimAssemblyState) {
        .primitive_mode = (enum ShaderPrimitiveMode)pg->primitive_mode,
        .polygon_mode = (enum ShaderPolygonMode)GET_MASK(
            raster, NV_PGRAPH_SETUPRASTER_FRONTFACEMODE),
        .last_provoking =
            GET_MASK(control_3, NV_PGRAPH_CONTROL_3_PROVOKING_VERTEX) ==
            NV_PGRAPH_CONTROL_3_PROVOKING_VERTEX_LAST,
        .flat_shading =
            GET_MASK(control_3, NV_PGRAPH_CONTROL_3_SHADEMODE) ==
            NV_PGRAPH_CONTROL_3_SHADEMODE_FLAT,
    };
}

/* Returns false for a format that cannot be fetched. */
static bool attribute_format(PGRAPHState *pg, unsigned int i,
                             const VertexAttribute *attr, uint8_t *kind)
{
    switch (attr->format) {
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D:
        pg->swizzle_attrs |= 1 << i;
        /* fall through */
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL:
        *kind = MTL_VERTEX_UBYTE_NORM;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S1:
        *kind = MTL_VERTEX_SHORT_NORM;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F:
        *kind = MTL_VERTEX_FLOAT;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K:
        *kind = MTL_VERTEX_SHORT;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP:
        pg->compressed_attrs |= 1 << i;
        *kind = MTL_VERTEX_INT;
        break;
    default:
        return false;
    }
    return attr->count >= 1 && attr->count <= 4 &&
           (*kind != MTL_VERTEX_INT || attr->count == 1);
}

/*
 * Attributes given as arrays, either in video memory or packed together in
 * pg->inline_array. provoking is the vertex whose values stay current after
 * the draw.
 */
static bool bind_arrays(NV2AState *d, Draw *draw, bool inline_data,
                        size_t inline_stride, uint32_t provoking)
{
    PGRAPHState *pg = &d->pgraph;
    size_t vram_size = memory_region_size(d->vram);

    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *attr = &pg->vertex_attributes[i];

        if (!attr->count) {
            pg->uniform_attrs |= 1 << i;
            continue;
        }

        uint16_t swizzle = pg->swizzle_attrs, compressed = pg->compressed_attrs;
        uint8_t kind;
        if (!attribute_format(pg, i, attr, &kind)) {
            return false;
        }

        size_t element_size = attr->size * attr->count;
        size_t stride = inline_data ? inline_stride : attr->stride;
        const uint8_t *base;
        size_t available;

        if (inline_data) {
            base = (const uint8_t *)pg->inline_array +
                   attr->inline_array_offset;
            available = pg->inline_array_length * 4;
            if (attr->inline_array_offset >= available) {
                return false;
            }
            available -= attr->inline_array_offset;
        } else {
            hwaddr dma_len;
            uint8_t *dma = nv_dma_map(
                d, attr->dma_select ? pg->dma_vertex_b : pg->dma_vertex_a,
                &dma_len);
            if (attr->offset >= dma_len) {
                return false;
            }
            base = dma + attr->offset;
            hwaddr addr = base - d->vram_ptr;
            if (addr >= vram_size) {
                return false;
            }
            available = vram_size - addr;
        }

        if (!stride) {
            /* Only the first element is used, as a constant */
            if (element_size > available) {
                return false;
            }
            pg->swizzle_attrs = swizzle;
            pg->compressed_attrs = compressed;
            pg->uniform_attrs |= 1 << i;
            pgraph_update_inline_value(attr, base);
            continue;
        }

        uint64_t end = (uint64_t)(draw->min_vertex + draw->num_vertices - 1) *
                           stride + element_size;
        if (end > available ||
            (uint64_t)provoking * stride + element_size > available) {
            return false;
        }

        pgraph_update_inline_value(attr, base + (size_t)provoking * stride);

        draw->buffers |= 1 << i;
        draw->kind[i] = kind;
        draw->count[i] = attr->count;
        draw->sources[i] = (Source) {
            .data = base + (size_t)draw->min_vertex * stride,
            .stride = stride,
            .element_size = element_size,
        };
    }
    return true;
}

/* Attributes given one value at a time, collected as arrays of float4. */
static void bind_inline_buffer(PGRAPHState *pg, Draw *draw)
{
    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *attr = &pg->vertex_attributes[i];

        if (!attr->inline_buffer_populated) {
            pg->uniform_attrs |= 1 << i;
            continue;
        }

        memcpy(attr->inline_value,
               attr->inline_buffer + (draw->num_vertices - 1) * 4,
               sizeof(attr->inline_value));
        draw->buffers |= 1 << i;
        draw->kind[i] = MTL_VERTEX_FLOAT;
        draw->count[i] = 4;
        draw->sources[i] = (Source) {
            .data = (const uint8_t *)attr->inline_buffer,
            .stride = 4 * sizeof(float),
            .element_size = 4 * sizeof(float),
        };
        attr->inline_buffer_populated = false;
    }
}

/* Work out which vertices the draw uses and where they are. */
static bool prepare_vertices(NV2AState *d, PrimAssemblyState assembly,
                             Draw *draw)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    PrimRewrite rewrite = { 0 };

    pg->compressed_attrs = 0;
    pg->uniform_attrs = 0;
    pg->swizzle_attrs = 0;

    if (pg->draw_arrays_length) {
        if (pg->draw_arrays_max_count <= pg->draw_arrays_min_start) {
            return false;
        }
        draw->min_vertex = pg->draw_arrays_min_start;
        draw->num_vertices = pg->draw_arrays_max_count - draw->min_vertex;
        rewrite = pgraph_prim_rewrite_ranges(
            &r->rewrite_buf, assembly, pg->draw_arrays_start,
            pg->draw_arrays_count, pg->draw_arrays_length);
        draw->indices = rewrite.indices;
        draw->num_indices = rewrite.num_indices;
        return draw->num_vertices <= MAX_VERTICES &&
               bind_arrays(d, draw, false, 0, pg->draw_arrays_max_count - 1);
    }

    if (pg->inline_elements_length) {
        rewrite = pgraph_prim_rewrite_indexed(&r->rewrite_buf, assembly,
                                              pg->inline_elements,
                                              pg->inline_elements_length);
        if (pgraph_prim_rewrite_needed(assembly)) {
            draw->indices = rewrite.indices;
            draw->num_indices = rewrite.num_indices;
        } else {
            draw->indices = pg->inline_elements;
            draw->num_indices = pg->inline_elements_length;
        }
        if (!draw->num_indices) {
            return false;
        }

        uint32_t min = UINT32_MAX, max = 0;
        for (unsigned int i = 0; i < draw->num_indices; i++) {
            min = MIN(min, draw->indices[i]);
            max = MAX(max, draw->indices[i]);
        }
        if (max - min >= MAX_VERTICES) {
            return false;
        }
        draw->min_vertex = min;
        draw->num_vertices = max - min + 1;
        return bind_arrays(d, draw, false, 0,
                           draw->indices[draw->num_indices - 1]);
    }

    uint32_t num_vertices;
    size_t vertex_size = 0;

    if (pg->inline_buffer_length) {
        num_vertices = pg->inline_buffer_length;
    } else if (pg->inline_array_length) {
        size_t offset = 0;
        for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
            VertexAttribute *attr = &pg->vertex_attributes[i];
            if (!attr->count) {
                continue;
            }
            offset = ROUND_UP(offset, attr->size);
            attr->inline_array_offset = offset;
            offset += attr->size * attr->count;
            offset = ROUND_UP(offset, attr->size);
        }
        vertex_size = offset;
        if (!vertex_size) {
            return false;
        }
        num_vertices = pg->inline_array_length * 4 / vertex_size;
    } else {
        return false;
    }

    if (!num_vertices) {
        return false;
    }
    draw->min_vertex = 0;
    draw->num_vertices = num_vertices;
    rewrite = pgraph_prim_rewrite_sequential(&r->rewrite_buf, assembly, 0,
                                             num_vertices);
    draw->indices = rewrite.indices;
    draw->num_indices = rewrite.num_indices;

    if (pg->inline_buffer_length) {
        bind_inline_buffer(pg, draw);
        return true;
    }
    return bind_arrays(d, draw, true, vertex_size, num_vertices - 1);
}

static MtlDepthState *get_depth_state(PGRAPHState *pg, bool stencil_available,
                                      bool holds_w)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    uint32_t control_0 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0);
    uint32_t control_1 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_1);
    uint32_t control_2 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_2);
    MtlDepthDesc desc;

    memset(&desc, 0, sizeof(desc));
    if (control_0 & NV_PGRAPH_CONTROL_0_ZENABLE) {
        desc.depth_test = true;
        desc.depth_write = !!(control_0 & NV_PGRAPH_CONTROL_0_ZWRITEENABLE);
        desc.depth_func = GET_MASK(control_0, NV_PGRAPH_CONTROL_0_ZFUNC);
        if (holds_w) {
            /* Stored the other way around: swap less and greater */
            static const uint8_t swapped[] = { 0, 4, 2, 6, 1, 5, 3, 7 };
            desc.depth_func = swapped[desc.depth_func & 7];
        }
    }
    if (stencil_available &&
        (control_1 & NV_PGRAPH_CONTROL_1_STENCIL_TEST_ENABLE)) {
        desc.stencil_test = true;
        desc.stencil_func =
            GET_MASK(control_1, NV_PGRAPH_CONTROL_1_STENCIL_FUNC);
        desc.read_mask =
            GET_MASK(control_1, NV_PGRAPH_CONTROL_1_STENCIL_MASK_READ);
        desc.write_mask =
            GET_MASK(control_1, NV_PGRAPH_CONTROL_1_STENCIL_MASK_WRITE);
        desc.op_fail = GET_MASK(control_2, NV_PGRAPH_CONTROL_2_STENCIL_OP_FAIL);
        desc.op_zfail =
            GET_MASK(control_2, NV_PGRAPH_CONTROL_2_STENCIL_OP_ZFAIL);
        desc.op_zpass =
            GET_MASK(control_2, NV_PGRAPH_CONTROL_2_STENCIL_OP_ZPASS);
    }

    MtlDepthState *state = g_hash_table_lookup(r->depth_states, &desc);
    if (!state) {
        state = mtl_depth_state_create(r->backend, &desc);
        if (state) {
            g_hash_table_insert(r->depth_states,
                                g_memdup2(&desc, sizeof(desc)), state);
        }
    }
    return state;
}

/* NULL if it could not be built, or (*pending) is still being built */
static MtlPipeline *get_pipeline(PGRAPHState *pg, const MtlProgram *program,
                                 const Draw *draw, const MtlSurface *color,
                                 bool has_depth, bool *pending)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    uint32_t control_0 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0);
    uint32_t blend = pgraph_reg_r(pg, NV_PGRAPH_BLEND);
    MtlPipelineDesc desc;

    memset(&desc, 0, sizeof(desc));
    desc.vertex = program->vsh->shader;
    desc.fragment = program->psh->shader;
    desc.color_format = color ? (int)color->format : MTL_NO_COLOR;
    desc.has_depth = has_depth;

    if (color) {
        desc.color_write =
            ((control_0 & NV_PGRAPH_CONTROL_0_RED_WRITE_ENABLE) ?
                 MTL_CHANNEL_R : 0) |
            ((control_0 & NV_PGRAPH_CONTROL_0_GREEN_WRITE_ENABLE) ?
                 MTL_CHANNEL_G : 0) |
            ((control_0 & NV_PGRAPH_CONTROL_0_BLUE_WRITE_ENABLE) ?
                 MTL_CHANNEL_B : 0) |
            ((control_0 & NV_PGRAPH_CONTROL_0_ALPHA_WRITE_ENABLE) ?
                 MTL_CHANNEL_A : 0);
        if (blend & NV_PGRAPH_BLEND_EN) {
            desc.blend = true;
            desc.blend_sfactor = GET_MASK(blend, NV_PGRAPH_BLEND_SFACTOR);
            desc.blend_dfactor = GET_MASK(blend, NV_PGRAPH_BLEND_DFACTOR);
            desc.blend_equation = GET_MASK(blend, NV_PGRAPH_BLEND_EQN);
        }
    }

    for (int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
        if (draw->buffers & (1 << i)) {
            desc.attributes[i].kind = draw->kind[i];
            desc.attributes[i].count = draw->count[i];
            /* Data that does not fit Metal's alignment is repacked */
            size_t stride = draw->sources[i].stride;
            desc.attributes[i].stride =
                stride % 4 ? ROUND_UP(draw->sources[i].element_size, 4) :
                             stride;
        }
    }

    MtlPipelineSlot *slot = g_hash_table_lookup(r->pipelines, &desc);
    if (!slot) {
        slot = g_new0(MtlPipelineSlot, 1);
        g_hash_table_insert(r->pipelines, g_memdup2(&desc, sizeof(desc)),
                            slot);
        /*
         * Pipelines of shaders that came from the disk cache are usually in
         * Metal's own cache too, and quick to make; build those now.
         */
        pgraph_mtl_build_pipeline(r, slot, &desc,
                                  program->vsh->fresh || program->psh->fresh);
    }
    if (r->build_now) {
        pgraph_mtl_wait_for_build(r, &slot->ready);
    }
    *pending = !qatomic_load_acquire(&slot->ready);
    return *pending ? NULL : slot->pipeline;
}

/* A contiguous run of source memory, copied once even if attributes share it */
typedef struct Block {
    const uint8_t *start, *end;
    size_t offset; /* In the ring */
} Block;

typedef struct CopyPlan {
    unsigned int num_blocks;
    Block blocks[MTL_NUM_ATTRIBUTES];
    uint16_t repack;
    size_t size;
} CopyPlan;

static int compare_blocks(const void *a, const void *b)
{
    const Block *x = a, *y = b;

    return x->start < y->start ? -1 : x->start > y->start;
}

static size_t source_length(const Source *source, uint32_t num_vertices)
{
    return (size_t)(num_vertices - 1) * source->stride + source->element_size;
}

static void plan_copies(const Draw *draw, CopyPlan *plan)
{
    Block blocks[MTL_NUM_ATTRIBUTES];
    unsigned int count = 0;

    memset(plan, 0, sizeof(*plan));

    for (int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
        if (!(draw->buffers & (1 << i))) {
            continue;
        }
        const Source *source = &draw->sources[i];
        if (source->stride % 4) {
            plan->repack |= 1 << i;
            plan->size += (size_t)draw->num_vertices *
                          ROUND_UP(source->element_size, 4);
            continue;
        }
        blocks[count].start = source->data;
        blocks[count].end =
            source->data + source_length(source, draw->num_vertices);
        count++;
    }

    qsort(blocks, count, sizeof(blocks[0]), compare_blocks);

    /*
     * Merge into an earlier block that reaches this one, if the shared copy
     * keeps both 4-byte aligned. Not only the last block: with positions and
     * normals of 6 bytes each (S32K/S1 triples, Morrowind's terrain), the
     * normals start a block at offset 6 and the colors at offset 12 belong
     * with the positions' block.
     */
    for (unsigned int i = 0; i < count; i++) {
        Block *target = NULL;
        for (unsigned int b = plan->num_blocks; b-- > 0;) {
            Block *block = &plan->blocks[b];
            if (blocks[i].start <= block->end &&
                !((blocks[i].start - block->start) % 4)) {
                target = block;
                break;
            }
        }
        if (target) {
            target->end = MAX(target->end, blocks[i].end);
        } else {
            plan->blocks[plan->num_blocks++] = blocks[i];
        }
    }

    for (unsigned int i = 0; i < plan->num_blocks; i++) {
        plan->size += plan->blocks[i].end - plan->blocks[i].start;
    }
}

static void copy_vertices(PGRAPHMtlState *r, const Draw *draw, CopyPlan *plan,
                          MtlDraw *out)
{
    for (unsigned int i = 0; i < plan->num_blocks; i++) {
        Block *block = &plan->blocks[i];
        size_t size = block->end - block->start;

        memcpy(mtl_ring_alloc(r->backend, size, &block->offset), block->start,
               size);
        r->stats.vertex_bytes += size;
    }

    for (int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
        if (!(draw->buffers & (1 << i))) {
            continue;
        }
        const Source *source = &draw->sources[i];

        if (plan->repack & (1 << i)) {
            size_t stride = ROUND_UP(source->element_size, 4);
            uint8_t *dst = mtl_ring_alloc(r->backend,
                                          stride * draw->num_vertices,
                                          &out->attribute_offsets[i]);
            for (uint32_t v = 0; v < draw->num_vertices; v++) {
                memcpy(dst + v * stride, source->data + v * source->stride,
                       source->element_size);
            }
            r->stats.vertex_bytes += stride * draw->num_vertices;
            continue;
        }

        /* The block must hold the whole range, up to the last vertex */
        const uint8_t *end =
            source->data + source_length(source, draw->num_vertices);
        for (unsigned int b = 0; b < plan->num_blocks; b++) {
            const Block *block = &plan->blocks[b];
            if (source->data >= block->start && end <= block->end &&
                !((source->data - block->start) % 4)) {
                out->attribute_offsets[i] =
                    block->offset + (source->data - block->start);
                break;
            }
        }
    }
    out->attributes = draw->buffers;
}

/* Vertex data may have been rendered by the GPU and not yet written back. */
static void sync_vertex_sources(NV2AState *d, const Draw *draw)
{
    for (int i = 0; i < MTL_NUM_ATTRIBUTES; i++) {
        if (!(draw->buffers & (1 << i))) {
            continue;
        }
        const uint8_t *data = draw->sources[i].data;
        if (data >= d->vram_ptr &&
            data < d->vram_ptr + memory_region_size(d->vram)) {
            pgraph_mtl_download_surfaces_in_range(
                d, data - d->vram_ptr,
                source_length(&draw->sources[i], draw->num_vertices));
        }
    }
}

/* Surface clip, within the target */
static bool scissor_rect(PGRAPHState *pg, MtlDraw *out, unsigned int width,
                         unsigned int height)
{
    unsigned int x = pg->surface_shape.clip_x, y = pg->surface_shape.clip_y;
    unsigned int w = pg->surface_shape.clip_width;
    unsigned int h = pg->surface_shape.clip_height;

    pgraph_apply_anti_aliasing_factor(pg, &x, &y);
    pgraph_apply_anti_aliasing_factor(pg, &w, &h);
    if (x >= width || y >= height || !w || !h) {
        return false;
    }

    out->scissor_x = x;
    out->scissor_y = y;
    out->scissor_width = MIN(w, width - x);
    out->scissor_height = MIN(h, height - y);
    return true;
}

/*
 * The guest limits draws to up to eight rectangles, or keeps them out of
 * those. Games nearly always leave the rectangles open, but a pixel shader
 * that tests them may discard pixels, so the GPU cannot rely on it to hide
 * what is behind and shades that as well. Fold the rectangles into the
 * scissor where that does the same. Returns false if the shader has to test
 * them.
 */
static bool fold_window_clip(PGRAPHState *pg, MtlDraw *out)
{
    bool exclusive = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER) &
                     NV_PGRAPH_SETUPRASTER_WINDOWCLIPTYPE;
    unsigned int right = out->scissor_x + out->scissor_width;
    unsigned int bottom = out->scissor_y + out->scissor_height;
    unsigned int x0 = 0, y0 = 0, x1 = 0, y1 = 0; /* All that they cover */

    for (int i = 0; i < 8; i++) {
        uint32_t x = pgraph_reg_r(pg, NV_PGRAPH_WINDOWCLIPX0 + i * 4);
        uint32_t y = pgraph_reg_r(pg, NV_PGRAPH_WINDOWCLIPY0 + i * 4);
        unsigned int left = GET_MASK(x, NV_PGRAPH_WINDOWCLIPX0_XMIN);
        unsigned int top = GET_MASK(y, NV_PGRAPH_WINDOWCLIPY0_YMIN);
        unsigned int end_x = GET_MASK(x, NV_PGRAPH_WINDOWCLIPX0_XMAX) + 1;
        unsigned int end_y = GET_MASK(y, NV_PGRAPH_WINDOWCLIPY0_YMAX) + 1;

        pgraph_apply_anti_aliasing_factor(pg, &left, &top);
        pgraph_apply_anti_aliasing_factor(pg, &end_x, &end_y);
        left = MAX(left, out->scissor_x);
        top = MAX(top, out->scissor_y);
        end_x = MIN(end_x, right);
        end_y = MIN(end_y, bottom);
        if (left >= end_x || top >= end_y) {
            continue;
        }
        if (exclusive) {
            return false;
        }

        if (x0 == x1 ||
            (left <= x0 && top <= y0 && end_x >= x1 && end_y >= y1)) {
            x0 = left;
            y0 = top;
            x1 = end_x;
            y1 = end_y;
        } else if (left < x0 || top < y0 || end_x > x1 || end_y > y1) {
            return false;
        }
    }

    if (!exclusive) {
        if (x0 == x1) {
            return false; /* Nothing is drawn: rare, so left to the shader */
        }
        out->scissor_x = x0;
        out->scissor_y = y0;
        out->scissor_width = x1 - x0;
        out->scissor_height = y1 - y0;
    }
    return true;
}

/*
 * Whether a draw puts together a picture that the game uses later, as opposed
 * to the frame or a scene: no depth or stencil test, into a texture. In a frame
 * a draw that is left out until its shader is built is there again a moment
 * later. Such a picture may be made only once and kept, with the draw missing.
 * Fable seems to do that for the hero's skin when he grows up: 160 draws were
 * left out in the seconds in which it read 37 drawn pictures back, and his face
 * stayed green.
 */
#define MAX_LINEAR_TEXTURE_SIZE 512

static bool makes_picture(const MtlSurface *color, bool tests)
{
    return color && !tests &&
           (color->swizzled || (color->width <= MAX_LINEAR_TEXTURE_SIZE &&
                                color->height <= MAX_LINEAR_TEXTURE_SIZE));
}

typedef enum DrawResult {
    DRAW_DONE,
    DRAW_NOTHING,   /* Legitimately nothing to rasterize */
    DRAW_NO_TARGET, /* A render target this renderer cannot handle yet */
    DRAW_NO_SHADER,
    DRAW_WAITING,   /* Its shaders or pipeline are still being built */
    DRAW_BAD_VERTICES,
} DrawResult;

static DrawResult left_out(MtlSurface *color)
{
    if (color) {
        color->incomplete = true;
    }
    return DRAW_WAITING;
}

static DrawResult draw_current(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    uint32_t control_0 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0);
    uint32_t raster = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER);
    bool color_write = pgraph_color_write_enabled(pg);
    bool depth_test = control_0 & NV_PGRAPH_CONTROL_0_ZENABLE;
    bool stencil_test = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_1) &
                        NV_PGRAPH_CONTROL_1_STENCIL_TEST_ENABLE;

    if (!(color_write || depth_test || stencil_test)) {
        return DRAW_NOTHING;
    }

    /* Vertex data sent outside of a begin/end block */
    if (pg->primitive_mode == PRIM_TYPE_INVALID ||
        pg->primitive_mode > PRIM_TYPE_POLYGON) {
        return DRAW_NOTHING;
    }

    PrimAssemblyState assembly = assembly_state(pg);
    enum ShaderPrimitiveMode output = pgraph_prim_rewrite_get_output_mode(
        assembly.primitive_mode, assembly.polygon_mode);
    bool rewritten = pgraph_prim_rewrite_needed(assembly);
    /* With rewriting turned off, Metal can only draw the basic types */
    if (!rewritten && assembly.primitive_mode != PRIM_TYPE_POINTS &&
        assembly.primitive_mode != PRIM_TYPE_LINES &&
        assembly.primitive_mode != PRIM_TYPE_TRIANGLES) {
        return DRAW_NOTHING;
    }

    Draw draw = { 0 };
    if (!prepare_vertices(d, assembly, &draw)) {
        return DRAW_BAD_VERTICES;
    }
    if (rewritten && !draw.num_indices) {
        return DRAW_NOTHING; /* Too few vertices for one primitive */
    }

    MtlDraw out;
    memset(&out, 0, sizeof(out));

    switch (output) {
    case PRIM_TYPE_POINTS:
        out.primitive = MTL_PRIM_POINTS;
        break;
    case PRIM_TYPE_LINES:
        out.primitive = MTL_PRIM_LINES;
        break;
    case PRIM_TYPE_TRIANGLES:
        if (assembly.polygon_mode == POLY_MODE_POINT) {
            return DRAW_NOTHING; /* Not supported */
        }
        out.primitive = MTL_PRIM_TRIANGLES;
        out.wireframe = assembly.polygon_mode == POLY_MODE_LINE;
        break;
    default:
        return DRAW_NOTHING;
    }

    if (raster & NV_PGRAPH_SETUPRASTER_CULLENABLE) {
        out.cull = GET_MASK(raster, NV_PGRAPH_SETUPRASTER_CULLCTRL);
        if (out.cull == NV_PGRAPH_SETUPRASTER_CULLCTRL_FRONT_AND_BACK) {
            if (out.primitive == MTL_PRIM_TRIANGLES) {
                return DRAW_NOTHING;
            }
            out.cull = 0;
        }
    }
    out.front_ccw = raster & NV_PGRAPH_SETUPRASTER_FRONTFACE;

    MtlSurface *color;
    MtlImage *depth;
    unsigned int width, height;
    if (!pgraph_mtl_bind_targets(d, color_write, depth_test || stencil_test,
                                 &color, &depth, &width, &height)) {
        return DRAW_NO_TARGET;
    }

    /*
     * A draw without depth or stencil test into the color target of the open
     * pass keeps that pass's depth buffer attached (tests off, no writes).
     * Dropping it would end the pass and start two more, each storing and
     * reloading the whole color and depth buffers from memory.
     */
    bool kept_depth = false;
    if (depth) {
        r->pass_depth = r->bound_depth;
    } else if (color && r->keep_pass_depth && r->pass_depth &&
               mtl_backend_pass_targets(r->backend, color->image,
                                        r->pass_depth->image)) {
        depth = r->pass_depth->image;
        kept_depth = true;
        r->stats.kept_depth_draws++;
    }
    if (!scissor_rect(pg, &out, width, height)) {
        return DRAW_NOTHING;
    }
    pg->no_window_clip = fold_window_clip(pg, &out);
    if (!pg->no_window_clip) {
        pgraph_mtl_note(r, "window clip tested in the pixel shader");
    }
    /*
     * The other way around: a draw without color writes, into the depth
     * buffer of the open pass, keeps that pass's color target attached with
     * nothing written to it. The target must cover all the draw touches.
     */
    if (color) {
        r->pass_color = color;
    } else if (depth && r->keep_pass_color && r->pass_color &&
               mtl_backend_pass_targets(r->backend, r->pass_color->image,
                                        depth) &&
               !r->pass_color->upload_pending &&
               out.scissor_x + out.scissor_width <= r->pass_color->width &&
               out.scissor_y + out.scissor_height <= r->pass_color->height &&
               mtl_image_half_scale(r->pass_color->image) ==
                   mtl_image_half_scale(depth)) {
        color = r->pass_color;
        r->stats.kept_color_draws++;
    }
    out.color = color ? color->image : NULL;
    out.depth = depth;
    out.viewport_width = width;
    out.viewport_height = height;

    unsigned int half_scale =
        mtl_image_half_scale(color ? color->image : depth);

    pg->zeta_holds_w =
        depth_test && r->bound_depth &&
        pgraph_mtl_prepare_depth(
            d, control_0 & NV_PGRAPH_CONTROL_0_Z_PERSPECTIVE_ENABLE);

    pgraph_mtl_find_signed_textures(pg);
    pgraph_mtl_find_border_colors(pg);
    r->build_now = makes_picture(color, depth_test || stencil_test);
    MtlProgram *program = pgraph_mtl_get_program(pg);
    if (r->build_now) {
        pgraph_mtl_wait_for_build(r, &program->vsh->ready);
        pgraph_mtl_wait_for_build(r, &program->psh->ready);
    }
    if (!pgraph_mtl_program_ready(program)) {
        return left_out(color);
    }
    if (!program->vsh->shader || !program->psh->shader) {
        return DRAW_NO_SHADER;
    }

    bool pending;
    out.pipeline =
        get_pipeline(pg, program, &draw, color, depth != NULL, &pending);
    if (pending) {
        return left_out(color);
    }
    if (!out.pipeline) {
        return DRAW_NO_SHADER;
    }
    if (depth) {
        /* No test is enabled when the depth buffer was only kept */
        out.depth_state = get_depth_state(
            pg,
            !kept_depth && pg->surface_shape.zeta_format ==
                               NV097_SET_SURFACE_FORMAT_ZETA_Z24S8,
            pg->zeta_holds_w);
        if (!out.depth_state) {
            return DRAW_NO_TARGET;
        }
        out.stencil_ref = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CONTROL_1),
                                   NV_PGRAPH_CONTROL_1_STENCIL_REF);
    }
    pgraph_argb_pack32_to_rgba_float(pgraph_reg_r(pg, NV_PGRAPH_BLENDCOLOR),
                                     out.blend_color);

    /*
     * Polygon offset: the vertex shader adds the constant part (depth comes
     * from the rasterizer on iOS), Metal's depth bias the slope part.
     */
    float offset_bias, offset_factor;
    if (depth && !kept_depth &&
        pgraph_glsl_get_polygon_offset(pg, &offset_bias,
                                                &offset_factor)) {
        r->stats.offset_draws++;
        if (pgraph_glsl_host_depth_only()) {
            /* Depth changes less per pixel on a scaled target */
            out.depth_slope = offset_factor * (half_scale / 2.0f);
            if (pg->zeta_holds_w) {
                out.depth_slope = -out.depth_slope;
            }
        }
        pgraph_mtl_note(r, "polygon offset bias %g factor %g, %s depth",
                        offset_bias, offset_factor,
                        pg->surface_shape.zeta_format ==
                                NV097_SET_SURFACE_FORMAT_ZETA_Z24S8 ?
                            "Z24S8" : "Z16");
    }
    memcpy(out.samplers, program->psh->layout.samplers,
           sizeof(program->psh->layout.samplers));

    /* Everything that may wait for the GPU comes before the reservation */
    if (pg->zpass_pixel_count_enable && !pg->clearing && r->queries) {
        /* The low bit marks draws into a target left at guest size */
        uint32_t unscaled = half_scale == 2 && r->half_scale > 2;
        if (!r->query_segment || r->new_query_needed ||
            (r->query_segment & 1) != unscaled) {
            r->query_segment = r->next_query_segment | unscaled;
            r->next_query_segment += 2;
            r->new_query_needed = false;
        }
        out.query = r->query_segment;
        r->stats.counted_draws++;
        pgraph_mtl_query_reserve(d);
    } else {
        r->query_segment = 0;
    }
    sync_vertex_sources(d, &draw);
    if (color) {
        pgraph_mtl_surface_upload_if_pending(d, color);
    }
    pgraph_mtl_bind_textures(d, program, color, &out);

    /*
     * Cylindrical texture wrapping (D3DRS_WRAPn) is not emulated: counted to
     * see whether a game relies on it.
     */
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        if (pgraph_is_texture_enabled(pg, i) &&
            (pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4) &
             (NV_PGRAPH_TEXADDRESS0_WRAP_U | NV_PGRAPH_TEXADDRESS0_WRAP_V |
              NV_PGRAPH_TEXADDRESS0_WRAP_P | NV_PGRAPH_TEXADDRESS0_WRAP_Q))) {
            r->stats.wrap_draws++;
            break;
        }
    }

    r->trace.frame_draws++;
    if (r->trace.active) {
        unsigned int vertices =
            draw.num_indices ? draw.num_indices : draw.num_vertices;
        pgraph_mtl_trace_draw(d, program, color, depth != NULL, &out,
                              vertices);
    }

    CopyPlan plan;
    plan_copies(&draw, &plan);

    size_t vertex_uniform_size = program->vsh->layout.uniform_size;
    size_t fragment_uniform_size = program->psh->layout.uniform_size;
    size_t index_size = (size_t)draw.num_indices * sizeof(uint32_t);

    if (!mtl_ring_reserve(r->backend,
                          plan.size + vertex_uniform_size +
                              fragment_uniform_size + index_size,
                          MTL_NUM_ATTRIBUTES + 3)) {
        return DRAW_BAD_VERTICES;
    }

    copy_vertices(r, &draw, &plan, &out);

    uint8_t *vertex_uniforms = NULL, *fragment_uniforms = NULL;
    if (vertex_uniform_size) {
        vertex_uniforms = mtl_ring_alloc(r->backend, vertex_uniform_size,
                                         &out.vertex_uniforms);
        out.has_vertex_uniforms = true;
    }
    if (fragment_uniform_size) {
        fragment_uniforms = mtl_ring_alloc(r->backend, fragment_uniform_size,
                                           &out.fragment_uniforms);
        out.has_fragment_uniforms = true;
    }
    pgraph_mtl_write_uniforms(pg, program, half_scale, vertex_uniforms,
                              fragment_uniforms);

    if (draw.num_indices) {
        uint32_t *indices =
            mtl_ring_alloc(r->backend, index_size, &out.index_offset);
        for (unsigned int i = 0; i < draw.num_indices; i++) {
            indices[i] = draw.indices[i] - draw.min_vertex;
        }
        out.index_count = draw.num_indices;
        mtl_draw(r->backend, &out);
    } else if (pg->draw_arrays_length) {
        for (unsigned int i = 0; i < pg->draw_arrays_length; i++) {
            if (pg->draw_arrays_count[i] <= 0) {
                continue;
            }
            out.vertex_start = pg->draw_arrays_start[i] - draw.min_vertex;
            out.vertex_count = pg->draw_arrays_count[i];
            mtl_draw(r->backend, &out);
        }
    } else {
        out.vertex_start = 0;
        out.vertex_count = draw.num_vertices;
        mtl_draw(r->backend, &out);
    }

    pg->draw_time++;
    if (depth_test && r->bound_depth &&
        (control_0 & NV_PGRAPH_CONTROL_0_ZWRITEENABLE)) {
        r->bound_depth->uniform = false;
    }
    bool depth_write = stencil_test ||
                       (depth_test &&
                        (control_0 & NV_PGRAPH_CONTROL_0_ZWRITEENABLE));
    pgraph_mtl_mark_drawn(d, color, color_write, depth_write);

    /* The backend submits batches of draws (mtl_backend_set_submit) */
    return DRAW_DONE;
}

/*
 * Reading the clock twice in every draw took about 1% of a core, just for the
 * log. Time one draw in this many (a prime, so as not to follow a pattern in
 * the game's draws) and count it for all of them.
 */
#define DRAW_TIME_EVERY 13

void pgraph_mtl_flush_draw(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    bool timed = ++r->draws_since_timed >= DRAW_TIME_EVERY;
    int64_t start = timed ? g_get_monotonic_time() : 0;

    switch (draw_current(d)) {
    case DRAW_DONE:
        r->stats.drawn++;
        break;
    case DRAW_NOTHING:
        break;
    case DRAW_NO_TARGET:
        r->stats.no_target++;
        break;
    case DRAW_NO_SHADER:
        r->stats.no_shader++;
        break;
    case DRAW_WAITING:
        r->stats.waiting_draws++;
        break;
    case DRAW_BAD_VERTICES:
        r->stats.bad_vertices++;
        break;
    }

    if (timed) {
        r->stats.draw_us += (g_get_monotonic_time() - start) * DRAW_TIME_EVERY;
        r->draws_since_timed = 0;
    }
}
