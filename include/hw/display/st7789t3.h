/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DISPLAY_ST7789T3_H
#define HW_DISPLAY_ST7789T3_H

#include "hw/core/qdev.h"

#define TYPE_ST7789T3 "st7789t3"
OBJECT_DECLARE_SIMPLE_TYPE(ST7789T3State, ST7789T3)

/* Default geometry (2-inch ST7789T3); "columns"/"rows" properties select
 * up to ST7789T3_MAX_* for the 3.5-inch ST7796S, whose modelled serial
 * commands are identical. */
#define ST7789T3_WIDTH 240
#define ST7789T3_HEIGHT 320
#define ST7789T3_MAX_WIDTH 320
#define ST7789T3_MAX_HEIGHT 480

/* Read-only component observation; not a guest pixel-injection interface. */
uint16_t st7789t3_pixel(ST7789T3State *s, unsigned x, unsigned y,
                      bool visible);
unsigned st7789t3_width(ST7789T3State *s);
unsigned st7789t3_height(ST7789T3State *s);
/* MADCTL[23:16], COLMOD[15:8], sleep/display/inversion flags[0:2]. */
uint32_t st7789t3_control_state(ST7789T3State *s);

/* Harness-only: last opcode[7:0], recognized[8], valid[9]; reset clears. */
uint32_t st7789t3_command_disposition(ST7789T3State *s);

/* Admission and transport receipt, not guest-accessible pixel injection. */
bool st7789t3_byte_ready(ST7789T3State *s);
uint64_t st7789t3_byte_transfers(ST7789T3State *s);

#endif
