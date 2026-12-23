/*
 * Independent synthetic DVP expectations; see rp2350-dvp/derivation.md.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The capture program and packing come from an MIT-licensed PIO camera driver,
 * Copyright (c) 2026 David Goodlad; rp2350-camera/LICENSE has its licence.
 * No DUT headers, register helpers, execution, or destination writes here.
 */
#ifndef RP2350_DVP_ORACLE_H
#define RP2350_DVP_ORACLE_H

#include <stddef.h>
#include <stdint.h>

#define DVP_ORACLE_WIDTH 240u
#define DVP_ORACLE_HEIGHT 180u
#define DVP_ORACLE_BYTES (DVP_ORACLE_WIDTH * DVP_ORACLE_HEIGHT)
#define DVP_ORACLE_WORDS (DVP_ORACLE_BYTES / 4u)
#define DVP_ORACLE_ENTRY 0u
#define DVP_ORACLE_WRAP_BOTTOM 2u
#define DVP_ORACLE_WRAP_TOP 5u

/* Origin zero; no relocatable operands, delays, or side-set. */
static const uint16_t dvp_oracle_capture_program[] = {
    0x2028, /* WAIT 0 PIN 8: VSYNC low */
    0x20a8, /* WAIT 1 PIN 8: VSYNC high */
    0x20a9, /* WAIT 1 PIN 9: HREF high; wrap bottom */
    0x20aa, /* WAIT 1 PIN 10: PCLK high */
    0x4008, /* IN PINS, 8 */
    0x202a, /* WAIT 0 PIN 10: PCLK low; wrap top */
};

/* Agreed digital convention, NOT a sensor image/ISP prediction. */
static inline uint8_t dvp_oracle_pattern_byte(uint32_t x, uint32_t y,
                                              uint32_t frame)
{
    return (uint8_t)(37 * (uint64_t)x + 17 * (uint64_t)y +
                     (((uint64_t)x * y) >> 3) + 29 * (uint64_t)frame + 3);
}

/* Caller supplies width*height host bytes; positive dimensions, no padding. */
static inline void dvp_oracle_pattern_fill(uint8_t *expected, uint32_t width,
                                         uint32_t height, uint32_t frame)
{
    uint32_t x, y;

    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            expected[(size_t)y * width + x] =
                dvp_oracle_pattern_byte(x, y, frame);
        }
    }
}

/* Four right-shift IN8 samples, autopush32, no DMA byte swap. */
static inline uint32_t dvp_oracle_pack4(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/* Literals independently calculated in Python, not by the helpers above. */
static const struct {
    uint32_t x, y, frame;
    uint8_t value;
} dvp_oracle_known_bytes[] = {
    { 0,   0,   0, 0x03 },
    { 1,   0,   0, 0x28 },
    { 7,   3,   0, 0x3b },
    { 3,   7,   0, 0xeb },
    { 17,  29,  0, 0xa2 },
    { 239, 179, 0, 0x54 },
    { 3,   7,   1, 0x08 },
    { 239, 179, 1, 0x71 },
};

/* Word index in a 240x180 row-major plane, not an x coordinate. */
static const struct {
    uint32_t index, frame, value;
} dvp_oracle_known_words[] = {
    { 0,     0, 0x724d2803 },
    { 1,     0, 0x06e1bc97 },
    { 60,    0, 0x835e3914 },
    { 1744,  0, 0xf3cba27a },
    { 10799, 0, 0x5419dda2 },
    { 0,     1, 0x8f6a4520 },
    { 10799, 1, 0x7136fabf },
};

#define DVP_ORACLE_FRAME0_SHA256 \
    "d72d8c6e8b0ec63bed31bffd6e76678fe4deebe5af5a07bb2e8cea332274d024"
#define DVP_ORACLE_FRAME1_SHA256 \
    "91bcc64f808ba125ae17138ca06c30c648f0cc10f11f521f57f319a23b6b66c2"

#endif /* RP2350_DVP_ORACLE_H */
