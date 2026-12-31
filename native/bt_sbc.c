/* SPDX-License-Identifier: Apache-2.0
 * Bluetooth A2DP 1.4.1, Appendix B. Eight-subband stereo SBC with loudness allocation.
 * All filter arithmetic is integer so the encoder can run in the kernel. */
#include "bt_sbc.h"

enum { BLOCKS = 16, SUBBANDS = 8, CHANNELS = 2, LANES = CHANNELS * SUBBANDS };

/* Table 8.24 (Proto_8_80), rounded to Q21. */
static const int32_t prototype[80] = {
    0, 328, 720, 1163, 1728, 2391, 3096, 3741,
    4219, 4412, 4183, 3390, 1892, -375, -3460, -7334,
    11869, 16839, 21933, 26733, 30729, 33354, 34018, 32125,
    27131, 18576, 6132, -10309, -30703, -54756, -81947, -111542,
    142604, 174032, 204630, 233196, 258504, 279476, 295181, 304905,
    308187, 304905, 295181, 279476, 258504, 233196, 204630, 174032,
    -142604, -111542, -81947, -54756, -30703, -10309, 6132, 18576,
    27131, 32125, 34018, 33354, 30729, 26733, 21933, 16839,
    -11869, -7334, -3460, -375, 1892, 3390, 4183, 4412,
    4219, 3741, 3096, 2391, 1728, 1163, 720, 328,
};

/* Q14 cosine((band + 0.5) * (phase - 4) * pi / 8). */
static const int16_t modulation[SUBBANDS][16] = {
    {11585, 13623, 15137, 16069, 16384, 16069, 15137, 13623, 11585, 9102, 6270, 3196, 0, -3196, -6270, -9102},
    {-11585, -3196, 6270, 13623, 16384, 13623, 6270, -3196, -11585, -16069, -15137, -9102, 0, 9102, 15137, 16069},
    {-11585, -16069, -6270, 9102, 16384, 9102, -6270, -16069, -11585, 3196, 15137, 13623, 0, -13623, -15137, -3196},
    {11585, -9102, -15137, 3196, 16384, 3196, -15137, -9102, 11585, 13623, -6270, -16069, 0, 16069, 6270, -13623},
    {11585, 9102, -15137, -3196, 16384, -3196, -15137, 9102, 11585, -13623, -6270, 16069, 0, -16069, 6270, 13623},
    {-11585, 16069, -6270, -9102, 16384, -9102, -6270, 16069, -11585, -3196, 15137, -13623, 0, 13623, -15137, 3196},
    {-11585, 3196, 6270, -13623, 16384, -13623, 6270, 3196, -11585, 16069, -15137, 9102, 0, -9102, 15137, -16069},
    {11585, -13623, 15137, -16069, 16384, -16069, 15137, -13623, 11585, -9102, 6270, -3196, 0, 3196, -6270, 9102},
};

/* Only one A2DP source is active. Reset filter history on a new stream. */
static int16_t history[CHANNELS][80];

void zos_sbc_reset(void) {
    for (unsigned ch = 0; ch < CHANNELS; ch++)
        for (unsigned i = 0; i < 80; i++) history[ch][i] = 0;
}

static void analyze(const int16_t *pcm, unsigned ch, int32_t *bands) {
    int16_t *buffer = history[ch];
    for (unsigned i = 80; i-- > SUBBANDS;) buffer[i] = buffer[i - SUBBANDS];
    for (unsigned i = 0; i < SUBBANDS; i++)
        buffer[7 - i] = pcm[CHANNELS * i + ch];

    int32_t phase[16];
    for (unsigned p = 0; p < 16; p++) {
        int64_t filtered = 0;
        for (unsigned i = p; i < 80; i += 16)
            filtered += (int64_t)prototype[i] * buffer[i];
        phase[p] = (int32_t)(filtered >> 13); /* Q8 audio sample units. */
    }
    for (unsigned b = 0; b < SUBBANDS; b++) {
        int64_t sample = 0;
        for (unsigned p = 0; p < 16; p++)
            sample += (int64_t)modulation[b][p] * phase[p];
        bands[b * CHANNELS + ch] = (int32_t)(sample >> 14);
    }
}

/* At a given slice, an active band gets two to sixteen bits. Refine the
 * slice until the next complete layer would exceed the negotiated bitpool. */
static int width_at_slice(int need, int slice) {
    int width = need - slice;
    if (width < 2) return 0;
    return width > 16 ? 16 : width;
}

static void allocate(const uint8_t scale[LANES], int pool, uint8_t bits[LANES]) {
    static const int8_t offset[SUBBANDS] = {-4, 0, 0, 0, 0, 0, 1, 2};
    int need[LANES];
    int slice = 0;
    for (unsigned i = 0; i < LANES; i++) {
        int loudness = scale[i] - offset[i / CHANNELS];
        need[i] = scale[i] == 0 ? -5 : (loudness > 0 ? loudness / 2 : loudness);
        if (need[i] > slice) slice = need[i];
    }
    for (;;) {
        int next_used = 0;
        for (unsigned i = 0; i < LANES; i++)
            next_used += width_at_slice(need[i], slice - 1);
        if (next_used > pool) break;
        slice--;
        if (next_used == pool) break;
    }
    int remaining = pool;
    for (unsigned i = 0; i < LANES; i++) {
        bits[i] = (uint8_t)width_at_slice(need[i], slice);
        remaining -= bits[i];
    }
    for (unsigned i = 0; i < LANES && remaining; i++) {
        if (bits[i] >= 2 && bits[i] < 16) {
            bits[i]++;
            remaining--;
        } else if (need[i] == slice + 1 && remaining >= 2) {
            bits[i] = 2;
            remaining -= 2;
        }
    }
    for (unsigned i = 0; i < LANES && remaining; i++) {
        if (bits[i] < 16) {
            bits[i]++;
            remaining--;
        }
    }
}

static uint8_t crc_byte(uint8_t crc, uint8_t value) {
    crc ^= value;
    for (unsigned i = 0; i < 8; i++)
        crc = (uint8_t)((crc << 1) ^ ((crc & 0x80) ? 0x1d : 0));
    return crc;
}

struct writer {
    uint8_t *out;
    uint32_t value;
    unsigned count;
};

static void put_bits(struct writer *w, unsigned width, uint32_t value) {
    w->value = (w->value << width) | value;
    w->count += width;
    while (w->count >= 8) {
        w->count -= 8;
        *w->out++ = (uint8_t)(w->value >> w->count);
    }
}

size_t zos_sbc_encode(const int16_t *pcm, uint8_t *dst, unsigned bitpool) {
    if (!pcm || !dst || bitpool < 2 || bitpool > ZOS_SBC_MAX_BITPOOL) return 0;
    int32_t samples[BLOCKS][LANES];
    uint8_t scale[LANES] = {0};
    for (unsigned block = 0; block < BLOCKS; block++) {
        for (unsigned ch = 0; ch < CHANNELS; ch++)
            analyze(pcm + block * LANES, ch, samples[block]);
        for (unsigned i = 0; i < LANES; i++) {
            int32_t value = samples[block][i];
            uint32_t magnitude = (uint32_t)(value < 0 ? -value : value);
            while (scale[i] < 15 && magnitude >= (512u << scale[i])) scale[i]++;
        }
    }

    dst[0] = 0x9c;
    dst[1] = 0xf9; /* 48 kHz, 16 blocks, stereo, loudness, eight subbands */
    dst[2] = (uint8_t)bitpool;
    uint8_t crc = crc_byte(crc_byte(0x0f, dst[1]), dst[2]);
    for (unsigned ch = 0; ch < CHANNELS; ch++)
        for (unsigned b = 0; b < SUBBANDS; b += 2) {
            uint8_t packed = (uint8_t)((scale[b * CHANNELS + ch] << 4) |
                                       scale[(b + 1) * CHANNELS + ch]);
            dst[4 + ch * 4 + b / 2] = packed;
            crc = crc_byte(crc, packed);
        }
    dst[3] = crc;

    uint8_t bits[LANES];
    allocate(scale, (int)bitpool, bits);
    struct writer w = {.out = dst + 12};
    for (unsigned block = 0; block < BLOCKS; block++)
        for (unsigned ch = 0; ch < CHANNELS; ch++)
            for (unsigned b = 0; b < SUBBANDS; b++) {
                unsigned i = b * CHANNELS + ch;
                if (!bits[i]) continue;
                unsigned levels = (1u << bits[i]) - 1;
                int32_t extent = 512 << scale[i];
                int32_t shifted = samples[block][i] + extent;
                uint32_t code = (uint32_t)(((uint64_t)shifted * levels) >> (10 + scale[i]));
                put_bits(&w, bits[i], code);
            }
    return (size_t)(w.out - dst);
}
