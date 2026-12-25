/*
 * ADPCM decoder from the ADPCM-XQ project: https://github.com/dbry/adpcm-xq
 *
 *                        Copyright (c) David Bryant
 *                           All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright notice,
 *       this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright notice,
 *       this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of Conifer Software nor the names of its contributors
 *       may be used to endorse or promote products derived from this software
 *       without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef ADPCM_DECODE_H
#define ADPCM_DECODE_H

/********************************* 4-bit ADPCM decoder ********************************/

/* Decode the block of ADPCM data into PCM. This requires no context because ADPCM blocks
 * are indeppendently decodable. This assumes that a single entire block is always decoded;
 * it must be called multiple times for multiple blocks and cannot resume in the middle of a
 * block.
 *
 * Parameters:
 *  outbuf          destination for interleaved PCM samples
 *  inbuf           source ADPCM block
 *  inbufsize       size of source ADPCM block
 *  channels        number of channels in block (must be determined from other context)
 *
 * Returns number of converted composite samples (total samples divided by number of channels)
 */

/*
 * For each step index and 4-bit code: how far the sample moves, shifted left by
 * ADPCM_DELTA_SHIFT, and the next step index times 16
 */
#define ADPCM_STEPS 89
#define ADPCM_DELTA_SHIFT 11
#define ADPCM_INDEX_MASK ((1 << ADPCM_DELTA_SHIFT) - 1)
static int32_t adpcm_codes[ADPCM_STEPS * 16];

static void adpcm_init(void)
{
    /* step table */
    static const uint16_t step_table[ADPCM_STEPS] = {
        7,     8,     9,     10,    11,    12,    13,    14,
        16,    17,    19,    21,    23,    25,    28,    31,
        34,    37,    41,    45,    50,    55,    60,    66,
        73,    80,    88,    97,    107,   118,   130,   143,
        157,   173,   190,   209,   230,   253,   279,   307,
        337,   371,   408,   449,   494,   544,   598,   658,
        724,   796,   876,   963,   1060,  1166,  1282,  1411,
        1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,
        3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
        7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
        32767
    };

    /* step index tables */
    static const int index_table[] = {
        /* adpcm data size is 4 */
        -1, -1, -1, -1, 2, 4, 6, 8
    };

    for (int index = 0; index < ADPCM_STEPS; index++) {
        for (int code = 0; code < 16; code++) {
            int step = step_table[index], delta = step >> 3;
            int next = index + index_table[code & 7];

            delta += code & 1 ? step >> 2 : 0;
            delta += code & 2 ? step >> 1 : 0;
            delta += code & 4 ? step : 0;
            delta = code & 8 ? -delta : delta;
            next = MAX(0, MIN(next, ADPCM_STEPS - 1));
            adpcm_codes[index * 16 + code] =
                delta * (1 << ADPCM_DELTA_SHIFT) + next * 16;
        }
    }
}

static int adpcm_decode_block(int16_t *outbuf, const uint8_t *inbuf,
                              size_t inbufsize, int channels)
{
    int samples = 1, chunks;
    int32_t pcmdata[2];
    int32_t index[2];

    if (inbufsize < (uint32_t) channels * 4)
        return 0;

    for (int ch = 0; ch < channels; ch++) {
        *outbuf++ = pcmdata[ch] = (int16_t) (inbuf [0] | (inbuf [1] << 8));
        index[ch] = (int8_t)inbuf[2];

        if (index [ch] < 0 || index [ch] > 88 || inbuf [3])     // sanitize the input a little...
            return 0;

        index[ch] *= 16;
        inbufsize -= 4;
        inbuf += 4;
    }

    chunks = inbufsize / (channels * 4);
    samples += chunks * 8;

    for (int ch = 0; ch < channels; ch++) {
        int32_t pcm = pcmdata[ch], at = index[ch];

        for (int chunk = 0; chunk < chunks; chunk++) {
            const uint8_t *in = &inbuf[(chunk * channels + ch) * 4];
            int16_t *out = &outbuf[chunk * channels * 8 + ch];
            uint32_t codes =
                in[0] | in[1] << 8 | in[2] << 16 | (uint32_t)in[3] << 24;

            for (int i = 0; i < 8; i++) {
                int32_t code = adpcm_codes[at + (codes & 0xf)];

                codes >>= 4;
                at = code & ADPCM_INDEX_MASK;
                pcm += code >> ADPCM_DELTA_SHIFT;
                pcm = pcm < -32768 ? -32768 : pcm > 32767 ? 32767 : pcm;
                out[i * channels] = pcm;
            }
        }
    }

    return samples;
}

#endif
