/*
 * Geforce NV2A PGRAPH Metal Renderer: frame trace
 *
 * Logs a few whole guest frames so that the way a game arranges video memory
 * can be read back. Runs of identical lines are collapsed.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"

#define TRACE_FRAMES 4
#define TRACE_MAX_LINES 900
#define TRACE_INTERVAL_US (30 * G_USEC_PER_SEC)
/* Frames with fewer draws are menus or loading screens */
#define TRACE_MIN_DRAWS 600
/* Draws this small are likely full screen passes or quads */
#define TRACE_SMALL_DRAW 8
/* For a frame asked for by a screenshot */
#define TRACE_MAX_FULL_FRAMES 8
#define TRACE_MAX_FULL_LINES 5000

static bool trace_requested;

void xemu_ios_trace_frame(void)
{
    qatomic_set(&trace_requested, true);
}

static void write_line(MtlTrace *trace)
{
    if (!trace->last_line) {
        return;
    }
    if (trace->repeats) {
        fprintf(stderr, "xemu_ios: metal: trace: %s (x%u)\n", trace->last_line,
                trace->repeats + 1);
    } else {
        fprintf(stderr, "xemu_ios: metal: trace: %s\n", trace->last_line);
    }
    g_free(trace->last_line);
    trace->last_line = NULL;
    trace->repeats = 0;
}

void pgraph_mtl_trace(PGRAPHMtlState *r, const char *format, ...)
{
    MtlTrace *trace = &r->trace;

    if (!trace->active || trace->lines >= (trace->full ? TRACE_MAX_FULL_LINES :
                                                         TRACE_MAX_LINES)) {
        return;
    }

    va_list args;
    va_start(args, format);
    char *line = g_strdup_vprintf(format, args);
    va_end(args);

    if (trace->last_line && !strcmp(line, trace->last_line)) {
        trace->repeats++;
        g_free(line);
        return;
    }
    write_line(trace);
    trace->last_line = line;
    trace->lines++;
}

static void end_pass(PGRAPHMtlState *r)
{
    if (r->trace.pass_draws) {
        pgraph_mtl_trace(r, "  %u draws in pass", r->trace.pass_draws);
    }
    r->trace.pass_draws = 0;
    r->trace.pass[0] = '\0';
}

/* Whether a range of video memory touches any render target */
static bool touches_target(PGRAPHMtlState *r, hwaddr addr, size_t length)
{
    MtlSurface *color;
    QTAILQ_FOREACH(color, &r->surfaces, entry) {
        if (color->vram_addr < addr + length &&
            addr < color->vram_addr + color->size) {
            return true;
        }
    }

    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        size_t size = (size_t)depth->width * depth->height * 4;
        if (depth->vram_addr < addr + length &&
            addr < depth->vram_addr + size) {
            return true;
        }
    }
    return false;
}

/*
 * The number of a draw's pixel shader. The first time, also log the state it
 * was made from, with the constants of this draw.
 */
static unsigned int trace_shader(PGRAPHMtlState *r, PGRAPHState *pg,
                                 const MtlProgram *program)
{
    MtlTrace *trace = &r->trace;
    const PshState *psh = &program->state.psh;

    unsigned int number =
        GPOINTER_TO_UINT(g_hash_table_lookup(trace->shaders, program->psh));
    if (number) {
        return number;
    }
    number = g_hash_table_size(trace->shaders) + 1;
    g_hash_table_insert(trace->shaders, program->psh, GUINT_TO_POINTER(number));

    GString *text = g_string_new(NULL);
    for (int i = 0; i < 4; i++) {
        g_string_append_printf(text, "%s%u", i ? "," : "",
                               (psh->shader_stage_program >> (i * 5)) & 0x1f);
    }
    g_string_append_printf(text, " inputs %08x control %08x final %08x %08x",
                           psh->other_stage_input, psh->combiner_control,
                           psh->final_inputs_0, psh->final_inputs_1);
    unsigned int stages = MIN(psh->combiner_control & 0xff, 8);
    for (unsigned int i = 0; i < stages; i++) {
        g_string_append_printf(
            text, " | rgb %08x>%08x a %08x>%08x c %08x %08x",
            psh->rgb_inputs[i], psh->rgb_outputs[i], psh->alpha_inputs[i],
            psh->alpha_outputs[i],
            pgraph_reg_r(pg, NV_PGRAPH_COMBINEFACTOR0 + i * 4),
            pgraph_reg_r(pg, NV_PGRAPH_COMBINEFACTOR1 + i * 4));
    }
    g_string_append_printf(text, " | c %08x %08x fog %08x bump",
                           pgraph_reg_r(pg, NV_PGRAPH_SPECFOGFACTOR0),
                           pgraph_reg_r(pg, NV_PGRAPH_SPECFOGFACTOR0 + 4),
                           pgraph_reg_r(pg, NV_PGRAPH_FOGCOLOR));
    for (int i = 0; i < 3; i++) {
        uint32_t m[4];
        float f[4];
        m[0] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT00 + 4 * i);
        m[1] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT01 + 4 * i);
        m[2] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT10 + 4 * i);
        m[3] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT11 + 4 * i);
        memcpy(f, m, sizeof(f));
        g_string_append_printf(text, " %g,%g,%g,%g", f[0], f[1], f[2], f[3]);
    }
    pgraph_mtl_trace(r, "  shader %u: modes %s", number, text->str);
    g_string_free(text, TRUE);
    return number;
}

void pgraph_mtl_trace_draw(NV2AState *d, const MtlProgram *program,
                           const MtlSurface *color, bool depth,
                           const MtlDraw *draw, unsigned int vertices)
{
    PGRAPHState *pg = &d->pgraph;
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    unsigned int zeta_addr = 0;

    if (depth) {
        DMAObject zeta = nv_dma_load(d, pg->dma_zeta);
        zeta_addr = zeta.address + pg->surface_zeta.offset;
    }

    char pass[sizeof(r->trace.pass)] = { 0 };
    snprintf(pass, sizeof(pass),
             "pass color %08x %ux%u format %u%s zeta %08x pitch %u",
             color ? (unsigned)color->vram_addr : 0, draw->viewport_width,
             draw->viewport_height, color ? pg->surface_shape.color_format : 0,
             color && color->swizzled ? " swizzled" : "", zeta_addr,
             depth ? pg->surface_zeta.pitch : 0);
    if (strcmp(pass, r->trace.pass)) {
        end_pass(r);
        memcpy(r->trace.pass, pass, sizeof(r->trace.pass));
        pgraph_mtl_trace(r, "%s", pass);
    }
    r->trace.pass_draws++;

    /* Every draw of the second traced frame, the notable ones otherwise */
    bool listed =
        r->trace.full || r->trace.frames == 2 || vertices <= TRACE_SMALL_DRAW;
    GString *textures = g_string_new(NULL);

    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        const MtlTextureSlot *slot = &r->texture_slots[i];

        if (program->psh->layout.samplers[i] == MTL_SAMPLER_NONE ||
            !pgraph_is_texture_enabled(pg, i)) {
            continue;
        }
        uint32_t address = pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4);
        bool wrap = address & (NV_PGRAPH_TEXADDRESS0_WRAP_U |
                               NV_PGRAPH_TEXADDRESS0_WRAP_V |
                               NV_PGRAPH_TEXADDRESS0_WRAP_P |
                               NV_PGRAPH_TEXADDRESS0_WRAP_Q);
        listed |= wrap || slot->surface != NULL || slot->depth != NULL ||
                  touches_target(r, slot->addr, slot->length);
        g_string_append_printf(
            textures, " t%d %08x %ux%u f%x %s", i, (unsigned)slot->addr,
            slot->shape.width, slot->shape.height, slot->shape.color_format,
            slot->depth ? "depth" :
            slot->surface ? "target" :
            slot->kind != MTL_SAMPLER_NONE ? "memory" : "missing");
        g_string_append_printf(
            textures, " a%x%s f%08x", address & 0xffff, wrap ? " WRAP" : "",
            pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4));
        if ((address & 0xf) == 4 || (address & 0xf00) == 0x400) {
            g_string_append_printf(
                textures, " b%08x",
                pgraph_reg_r(pg, NV_PGRAPH_BORDERCOLOR0 + i * 4));
        }
    }

    if (!listed) {
        g_string_free(textures, TRUE);
        return;
    }

    /* Arrays as index:format/count/stride, then the constant ones */
    GString *attrs = g_string_new(NULL);
    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        const VertexAttribute *attr = &pg->vertex_attributes[i];
        if (attr->count && !(pg->uniform_attrs & (1 << i))) {
            g_string_append_printf(attrs, " %d:%x/%u/%u", i, attr->format,
                                   attr->count, attr->stride);
        }
    }

    char shader[16] = "";
    if (r->trace.full) {
        snprintf(shader, sizeof(shader), " s%u", trace_shader(r, pg, program));
    }

    pgraph_mtl_trace(
        r,
        "  draw v%u p%u%s c0 %08x c3 %08x blend %08x at %u,%u %ux%u%s |%s "
        "const %04x",
        vertices, pg->primitive_mode, shader,
        pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0),
        pgraph_reg_r(pg, NV_PGRAPH_CONTROL_3),
        pgraph_reg_r(pg, NV_PGRAPH_BLEND), draw->scissor_x, draw->scissor_y,
        draw->scissor_width, draw->scissor_height, textures->str, attrs->str,
        pg->uniform_attrs);
    g_string_free(textures, TRUE);
    g_string_free(attrs, TRUE);
}

void pgraph_mtl_trace_flip(NV2AState *d)
{
    PGRAPHMtlState *r = d->pgraph.mtl_renderer_state;
    MtlTrace *trace = &r->trace;
    unsigned int draws = trace->frame_draws;
    int64_t now = g_get_monotonic_time();

    trace->frame_draws = 0;

    if (trace->active) {
        end_pass(r);
        write_line(trace);
        fprintf(stderr, "xemu_ios: metal: trace: end of frame %u, %u draws, "
                "display start %08x\n", trace->frames, draws,
                (unsigned)d->pcrtc.start);
        trace->active = false;
        if (trace->full) {
            trace->full = false;
            g_hash_table_remove_all(trace->shaders);
        } else if (draws < TRACE_MIN_DRAWS) {
            /* A loading screen or menu after all: try another frame soon */
            trace->frames--;
            trace->next_us = now + G_USEC_PER_SEC;
        }
        return;
    }

    bool requested = qatomic_xchg(&trace_requested, false) &&
                     trace->full_frames < TRACE_MAX_FULL_FRAMES;
    if (!requested && (trace->frames >= TRACE_FRAMES ||
                       draws < TRACE_MIN_DRAWS || now < trace->next_us)) {
        return;
    }

    trace->active = true;
    trace->lines = 0;
    if (requested) {
        trace->full = true;
        if (!trace->shaders) {
            trace->shaders = g_hash_table_new(NULL, NULL);
        }
        trace->full_frames++;
        pgraph_mtl_trace(r,
                         "start of frame for screenshot %u, display start "
                         "%08x",
                         trace->full_frames, (unsigned)d->pcrtc.start);
    } else {
        trace->frames++;
        trace->next_us = now + TRACE_INTERVAL_US;
        pgraph_mtl_trace(r, "start of frame %u, display start %08x",
                         trace->frames, (unsigned)d->pcrtc.start);
    }

    MtlSurface *color;
    QTAILQ_FOREACH(color, &r->surfaces, entry) {
        pgraph_mtl_trace(r, "have color %08x %ux%u pitch %u%s",
                         (unsigned)color->vram_addr, color->width,
                         color->height, color->pitch,
                         color->swizzled ? " swizzled" : "");
    }
    MtlDepthSurface *depth;
    QTAILQ_FOREACH(depth, &r->depth_surfaces, entry) {
        pgraph_mtl_trace(r, "have depth %08x %ux%u",
                         (unsigned)depth->vram_addr, depth->width,
                         depth->height);
    }
}

void pgraph_mtl_trace_finalize(PGRAPHMtlState *r)
{
    write_line(&r->trace);
    r->trace.active = false;
    r->trace.full = false;
    g_clear_pointer(&r->trace.shaders, g_hash_table_destroy);
}
