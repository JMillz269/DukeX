/*
 * MCPX DSP DMA
 *
 * Copyright (c) 2015 espes
 * Copyright (c) 2020-2021 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/compiler.h"
#include "debug.h"
#include "dsp_dma.h"
#include "dsp_dma_regs.h"
#include "interp/dsp_cpu_regs.h"

#ifdef DEBUG

const char *buffer_names[] = {
    "fifo0",            /* 0x0 */
    "fifo1",            /* 0x1 */
    "fifo2",            /* 0x2 */
    "fifo3",            /* 0x3 */
    "<unknown-0x4>",    /* 0x4 */
    "<unknown-0x5>",    /* 0x5 */
    "<unknown-0x6>",    /* 0x6 */
    "<unknown-0x7>",    /* 0x7 */
    "<unknown-0x8>",    /* 0x8 */
    "<unknown-0x9>",    /* 0x9 */
    "<unknown-0xa>",    /* 0xA */
    "<unknown-0xb>",    /* 0xB */
    "<unknown-0xc>",    /* 0xC */
    "<unknown-0xd>",    /* 0xD */
    "scratch-circular", /* 0xE */
    "scratch"           /* 0xF */
};

const char *format_names[] = {
    "8 bit",         /* 0x0 */
    "16 bit",        /* 0x1 */
    "24 bit msb",    /* 0x2 */
    "32 bit",        /* 0x3 */
    "<invalid-0x4>", /* 0x4 */
    "<invalid-0x5>", /* 0x5 */
    "24 bit lsb",    /* 0x6 */
    "<invalid-0x7>"  /* 0x7 */
};

const char *space_names[] = {
    "x", /* DSP_SPACE_X, 0x0 */
    "y", /* DSP_SPACE_Y, 0x1 */
    "p"  /* DSP_SPACE_P, 0x2 */
};

#endif

static void scratch_circular_copy(
    DSPDMAState *s,
    uint32_t     scratch_base,
    uint32_t    *scratch_offset,
    uint32_t     scratch_size,
    uint32_t     transfer_size,
    uint8_t     *scratch_buf,
    int          direction)
{
    if (*scratch_offset >= scratch_size) {
        // fprintf(stderr, "Initial scratch offset exceeds scratch size! Wrapping\n");
        *scratch_offset = 0;
    }

    uint32_t buf_offset = 0;

    while (transfer_size > 0) {
        size_t bytes_until_wrap = scratch_size - *scratch_offset;
        size_t chunk_size = MIN(transfer_size, bytes_until_wrap);
        uint32_t scratch_addr = scratch_base + *scratch_offset;

        // R/W to scratch memory from chunk in buffer
        s->scratch_rw(s->rw_opaque, &scratch_buf[buf_offset], scratch_addr, chunk_size, direction);

        // Advance scratch pointer, wrap if we've reached the end
        *scratch_offset += chunk_size;
        if (*scratch_offset >= scratch_size) {
            *scratch_offset = 0;
        }

        transfer_size -= chunk_size;
        buf_offset += chunk_size;
    }
}

static uint32_t dma_read_word(DSPDMAState *s, const uint32_t *ptr, int space,
                              uint32_t addr, uint32_t i)
{
    return ptr ? ptr[i] & 0xffffff :
                 s->mem_read(s->mem_opaque, space, addr + i);
}

/* Copy words of DSP memory to every @step-th sample of @buf */
static void dma_read_words(DSPDMAState *s, const uint32_t *ptr, int space,
                           uint32_t addr, uint32_t count, uint8_t *buf,
                           unsigned int item_size, uint32_t step)
{
    if (item_size == 2) {
        uint16_t *out = (uint16_t *)buf;
        for (uint32_t i = 0; i < count; i++) {
            out[i * step] = dma_read_word(s, ptr, space, addr, i) >> 8;
        }
        return;
    }

    assert((!count || item_size == 4) && "Invalid dsp dma item size");
    uint32_t *restrict out = (uint32_t *)buf;
    if (ptr && step == 1) {
        for (uint32_t i = 0; i < count; i++) {
            out[i] = ptr[i] & 0xffffff;
        }
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        out[i * step] = dma_read_word(s, ptr, space, addr, i);
    }
}

/* Copy the samples in @buf to words of DSP memory */
static void dma_write_words(DSPDMAState *s, uint32_t *restrict ptr, int space,
                            uint32_t addr, uint32_t count, const uint8_t *buf,
                            unsigned int item_size)
{
    const uint16_t *in16 = (const uint16_t *)buf;
    const uint32_t *in32 = (const uint32_t *)buf;

    assert((!count || item_size == 2 || item_size == 4) &&
           "Invalid dsp dma item size");
    if (ptr && space != DSP_SPACE_P) {
        if (item_size == 2) {
            for (uint32_t i = 0; i < count; i++) {
                ptr[i] = in16[i] << 8;
            }
        } else {
            for (uint32_t i = 0; i < count; i++) {
                ptr[i] = in32[i] & 0xffffff;
            }
        }
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = item_size == 2 ? in16[i] << 8 : in32[i] & 0xffffff;
        if (!ptr || (ptr[i] & 0xffffff) != v) {
            s->mem_write(s->mem_opaque, space, addr + i, v);
        }
    }
}

static void dsp_dma_run(DSPDMAState *s)
{
    if (!(s->control & DMA_CONTROL_RUNNING)
        || (s->control & DMA_CONTROL_FROZEN)) {
        return;
    }

    while (!(s->next_block & NODE_POINTER_EOL)) {
        uint32_t addr = s->next_block & NODE_POINTER_VAL;
        uint32_t block_addr = 0;
        int block_space = DSP_SPACE_X;

        if (addr < 0x1800) {
            assert(addr+6 < 0x1800);
            block_space = DSP_SPACE_X;
            block_addr = addr;
        } else if (addr >= 0x1800 && addr < 0x2000) { //?
            assert(addr+6 < 0x2000);
            block_space = DSP_SPACE_Y;
            block_addr = addr - 0x1800;
        } else if (addr >= 0x2800 && addr < 0x3800) { //?
            assert(addr+6 < 0x3800);
            block_space = DSP_SPACE_P;
            block_addr = addr - 0x2800;
        } else {
            assert(!"Dsp dma space address out of range");
        }

        /* A call for each word took longer than the rest of the transfer */
        uint32_t *node = s->mem_ptr ? s->mem_ptr(s->mem_ptr_opaque, block_space,
                                                 block_addr, 7) :
                                      NULL;
        uint32_t fields[7];
        for (int i = 0; i < ARRAY_SIZE(fields); i++) {
            fields[i] = dma_read_word(s, node, block_space, block_addr, i);
        }

        uint32_t next_block = fields[0];
        uint32_t control = fields[1];
        uint32_t count = fields[2];
        uint32_t dsp_offset = fields[3];
        uint32_t scratch_offset = fields[4];
        uint32_t scratch_base = fields[5];
        uint32_t scratch_size = fields[6] + 1;

        s->next_block = next_block;
        if (s->next_block & NODE_POINTER_EOL) {
            s->eol = true;
        }

        /* Decode control word */
        bool     dsp_interleave          = (control >> 0) & 1;
        bool     direction               = control & NODE_CONTROL_DIRECTION;
        uint32_t unk2                    = (control >>  2) & 0x3;
        bool     buffer_offset_writeback = (control >>  4) & 1;
        uint32_t buf_id                  = (control >>  5) & 0xf;
        // bool     unk9                    = (control >>  9) & 1; /* FIXME: What does this do? */
        uint32_t format                  = (control >> 10) & 0x7;
        bool     unk13                   = (control >> 13) & 1;
        // uint32_t dsp_step                = (control >> 14) & 0x3FF; // FIXME

        /* Check for unhandled control settings */
        assert(unk2 == 0x0);
        assert(unk13 == false);

        /* Decode count for interleaved mode */
        uint32_t channel_count = (count & 0xF) + 1;
        uint32_t block_count = count >> 4;

        unsigned int item_size = 4;
        // bool lsb = (format == 6); // FIXME

        switch(format) {
        case 0:
            item_size = 1;
            break;
        case 1:
            item_size = 2;
            break;
        case 2:
        case 6:
            item_size = 4;
            break;
        default:
            fprintf(stderr, "Unknown dsp dma format: 0x%x\n", format);
            assert(!"Unknown dsp dma format");
            break;
        }

        size_t scratch_addr = scratch_base + scratch_offset;
        uint32_t mem_address = 0;
        int mem_space = DSP_SPACE_X;

        if (dsp_offset < 0x1800) {
            assert(dsp_offset+count < 0x1800);
            mem_space = DSP_SPACE_X;
            mem_address = dsp_offset;
        } else if (dsp_offset >= 0x1800 && dsp_offset < 0x2000) { //?
            assert(dsp_offset+count < 0x2000);
            mem_space = DSP_SPACE_Y;
            mem_address = dsp_offset - 0x1800;
        } else if (dsp_offset >= 0x2800 && dsp_offset < 0x3800) { //?
            assert(dsp_offset+count < 0x3800);
            mem_space = DSP_SPACE_P;
            mem_address = dsp_offset - 0x2800;
        } else {
            fprintf(stderr, "Attempt to access %08x\n", dsp_offset);
            assert(!"Dsp dma offset out of range");
        }

        size_t transfer_size = count * item_size;

        uint32_t *mem = NULL;
        if (s->mem_ptr) {
            uint32_t words = direction && dsp_interleave ?
                                 block_count * channel_count :
                                 count;
            mem = s->mem_ptr(s->mem_ptr_opaque, mem_space, mem_address, words);
        }

        // FIXME: Remove this intermediate buffer
        static uint8_t *scratch_buf = NULL;
        static ssize_t scratch_buf_size = -1;
        if (count * item_size > scratch_buf_size) {
            scratch_buf_size = count * item_size;
            scratch_buf = malloc(scratch_buf_size);
        }

        if (direction) {
            if (dsp_interleave) {
                // FIXME: Above xfer size calculation instead of
                // overwriting here
                transfer_size = block_count * item_size * channel_count;

                // Interleave samples
                for (uint32_t ch = 0; ch < channel_count; ch++) {
                    uint32_t at = ch * block_count;
                    dma_read_words(s, mem ? mem + at : NULL, mem_space,
                                   mem_address + at, block_count,
                                   scratch_buf + ch * item_size, item_size,
                                   channel_count);
                }
            } else {
                dma_read_words(s, mem, mem_space, mem_address, count,
                               scratch_buf, item_size, 1);
            }

            /* FIXME: Move to function; then reuse for both directions */
            switch (buf_id) {
            case 0x0:
            case 0x1:
            case 0x2:
            case 0x3:
                s->fifo_rw(s->rw_opaque, scratch_buf, buf_id, transfer_size, 1);
                break;
            case 0xE:
                scratch_circular_copy(s, scratch_base, &scratch_offset, scratch_size, transfer_size, scratch_buf, 1);
                break;
            case 0xF:
                s->scratch_rw(s->rw_opaque, scratch_buf, scratch_addr, transfer_size, 1);
                break;
            default:
                fprintf(stderr, "Unknown DSP DMA buffer: 0x%x\n", buf_id);
                assert(!"Unknown dsp dma buffer");
                break;
            }
        } else {
            assert(!dsp_interleave);

            if (buf_id == 0xe) {
                scratch_circular_copy(s, scratch_base, &scratch_offset, scratch_size, transfer_size, scratch_buf, 0);
            } else if (buf_id == 0xf) {
                s->scratch_rw(s->rw_opaque, scratch_buf, scratch_addr, transfer_size, 0);
            } else {
                fprintf(stderr, "Unhandled DSP DMA buffer: 0x%x\n", buf_id);
                assert(!"Unhandled dsp dma buffer");
            }

            dma_write_words(s, mem, mem_space, mem_address, count, scratch_buf,
                            item_size);
        }

        if (buffer_offset_writeback) {
            if (node && block_space != DSP_SPACE_P) {
                node[4] = scratch_offset & 0xffffff;
            } else {
                s->mem_write(s->mem_opaque, block_space, block_addr + 4,
                             scratch_offset);
            }
        }

    }
}

uint32_t dsp_dma_read(DSPDMAState *s, DSPDMARegister reg)
{
    switch (reg) {
    case DMA_CONFIGURATION:
        return s->configuration;
    case DMA_CONTROL:
        if (s->control & DMA_CONTROL_RUNNING) {
            s->dma_read_count++;
            if (s->dma_read_count > 2) {
                s->control &= ~DMA_CONTROL_RUNNING;
                s->control |= DMA_CONTROL_STOPPED;
                s->dma_read_count = 0;
            }
        }
        return s->control;
    case DMA_START_BLOCK:
        return s->start_block;
    case DMA_NEXT_BLOCK:
        return s->next_block;
    default:
        assert(!"Invalid register for dsp_dma_read");
    }
    return 0;
}

void dsp_dma_write(DSPDMAState *s, DSPDMARegister reg, uint32_t v)
{
    switch (reg) {
    case DMA_CONFIGURATION:
        s->configuration = v;
        break;
    case DMA_CONTROL:
        switch(v & DMA_CONTROL_ACTION) {
        case DMA_CONTROL_ACTION_START:
            s->control |= DMA_CONTROL_RUNNING;
            s->control &= ~DMA_CONTROL_STOPPED;
            s->dma_read_count = 0;
            break;
        case DMA_CONTROL_ACTION_STOP:
            s->control |= DMA_CONTROL_STOPPED;
            s->control &= ~DMA_CONTROL_RUNNING;
            break;
        case DMA_CONTROL_ACTION_FREEZE:
            s->control |= DMA_CONTROL_FROZEN;
            break;
        case DMA_CONTROL_ACTION_UNFREEZE:
            s->control &= ~DMA_CONTROL_FROZEN;
            break;
        default:
            assert(!"Invalid DMA_CONTROL action");
            break;
        }
        dsp_dma_run(s);

        // IDK about this, but need to stop somehow?
        // s->control |= DMA_CONTROL_STOPPED;
        break;
    case DMA_START_BLOCK:
        s->start_block = v;
        break;
    case DMA_NEXT_BLOCK:
        s->next_block = v;
        break;
    default:
        assert(!"Invalid dma write register");
    }
}

