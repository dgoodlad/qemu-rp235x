/*
 * ST7789T3 subset: four-line serial, RGB565 GRAM, MADCTL.MV=0 controls.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Parser and addressing adapted from MIT-licensed code:
 * Copyright (c) 2026 David Goodlad
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Renode's command-context/GRAM separation is used as a design pattern, not
 * its endian or invalid-window policy. GPIO/QOM follows native QEMU devices;
 * no donor singleton console, skin, packed transfer, or runtime is imported.
 * Primary authority: ST7789T3 V1.0 sections 8.4.2, 8.5, 8.6, 8.7.2,
 * 8.8.42, 8.12, 9.1.2, 9.1.20..22, 9.1.28.
 */
#include "qemu/osdep.h"
#include "hw/display/st7789t3.h"
#include "hw/ssi/ssi.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "trace.h"

enum { SCL, SDA, DC, CS, RESX, BACKLIGHT, PIN_COUNT };

struct ST7789T3State {
    SSIPeripheral parent_obj;
    uint64_t byte_transfers;
    uint32_t width, height;
    uint16_t gram[ST7789T3_MAX_HEIGHT][ST7789T3_MAX_WIDTH];
    bool pin[PIN_COUNT];
    uint8_t shift, bits, command, count;
    uint8_t madctl, colmod, high;
    bool have_high;
    bool sleep_in, display_on, inversion_on;
    uint32_t disposition;
    uint16_t x0, x1, y0, y1, x, y;
};

/* Resets command state, never GRAM. No power-on GRAM content is promised. */
static void panel_reset(ST7789T3State *s, bool hardware)
{
    s->shift = s->bits = s->command = s->count = 0;
    s->have_high = false;
    s->disposition = 0;
    if (hardware) {
        s->madctl = 0;
        /*
         * T3 9.1.32/RDDCOLMOD: control interface defaults to 18 bits/pixel.
         * Upper RGB-interface field zero is a model convention, not sourced
         * silicon reset state. SWRESET preserves both parameter bytes.
         */
        s->colmod = 6;
    }
    s->sleep_in = true;
    s->display_on = s->inversion_on = false;
    s->x0 = s->y0 = s->x = s->y = 0;
    s->x1 = s->width - 1;
    s->y1 = s->height - 1;
}

/*
 * Capture even identical consecutive repaints and sub-frame damage. A
 * host poll can miss a whole window or land in the middle of its pixels.
 */
static void trace_window(ST7789T3State *s)
{
    if (trace_event_get_state_backends(TRACE_RP2350_PROFILE_PANEL)) {
        g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
        uint16_t row[ST7789T3_MAX_WIDTH];

        for (unsigned y = 0; y < s->height; y++) {
            for (unsigned x = 0; x < s->width; x++) {
                row[x] = cpu_to_be16(s->gram[y][x]);
            }
            g_checksum_update(sum, (uint8_t *)row, s->width * sizeof(*row));
        }
        trace_rp2350_profile_panel(s->x0, s->y0, s->x1, s->y1,
                                   st7789t3_control_state(s),
                                   g_checksum_get_string(sum));
    }
}

static void panel_byte(ST7789T3State *s, uint8_t byte, bool data)
{
    if (!data) {
        bool recognized = true;

        s->command = byte;
        s->count = 0;
        s->have_high = false;
        switch (byte) {
        case 0x00:
            /* T3 9.1.1: NOP is an empty command in every supported state. */
            break;
        case 0x01:
            panel_reset(s, false);
            break;
        case 0x10:
            s->sleep_in = true;
            break;
        case 0x11:
            s->sleep_in = false;
            break;
        case 0x13:
            /*
             * T3 9.1.14: no effect when already normal (the reset default).
             * Partial-mode commands are not implemented by this model.
             */
            break;
        case 0x20:
            s->inversion_on = false;
            break;
        case 0x21:
            s->inversion_on = true;
            break;
        case 0x28:
            s->display_on = false;
            break;
        case 0x29:
            s->display_on = true;
            break;
        case 0x2c:
            s->x = s->x0;
            s->y = s->y0;
            break;
        case 0x2a: case 0x2b: case 0x36: case 0x3a: case 0x3c:
            break;
        default:
            recognized = false;
            qemu_log_mask(LOG_UNIMP, "st7789t3: NOT-IMPLEMENTED command %02x\n",
                          byte);
            break;
        }
        /* Test observation, not a guest register or parameter verdict. */
        s->disposition = 0x200 | (recognized << 8) | byte;
        return;
    }
    switch (s->command) {
    case 0x2a: case 0x2b:
        if (s->count < 4) {
            uint16_t *address = s->command == 0x2a ?
                (s->count < 2 ? &s->x0 : &s->x1) :
                (s->count < 2 ? &s->y0 : &s->y1);

            /* T3 8.5: completed parameters survive a new command. */
            *address = s->count & 1 ? (*address & 0xff00) | byte :
                (*address & 0x00ff) | (byte << 8);
            s->count++;
        }
        break;
    case 0x36: case 0x3a:
        if (!s->count++) {
            if (s->command == 0x36) {
                s->madctl = byte;
            } else {
                s->colmod = byte;
            }
            if ((s->madctl & ~0xc8) || (s->colmod & 7) != 5) {
                qemu_log_mask(LOG_UNIMP,
                    "st7789t3: NOT-IMPLEMENTED: only MV0 MX/MY/BGR and "
                    "control RGB565 supported\n");
            }
        }
        s->count = 1;
        break;
    case 0x2c: case 0x3c:
        /* Unsupported geometry/format fails closed; not a silicon policy. */
        /*
         * COLMOD[2:0] controls serial pixels; [6:4] is the separate RGB port.
         * Thus both 05 and 55 select RGB565 here (T3 section 9.1.32).
         */
        if ((s->madctl & ~0xc8) || (s->colmod & 7) != 5 || s->x0 > s->x1 ||
            s->y0 > s->y1 || s->x1 >= s->width ||
            s->y1 >= s->height) {
            break;
        }
        if (!s->have_high) {
            s->high = byte;
            s->have_high = true;
            break;
        }
        s->have_high = false;
        /*
         * MV0 counters traverse the inclusive command window X then Y.
         * MX/MY select physical RAM mirrors (T3 8.12, 9.1.28). BGR is source
         * output ordering, never a swap of canonical GRAM color channels.
         */
        unsigned x = (s->madctl & 0x40) ? s->width - 1 - s->x : s->x;
        unsigned y = (s->madctl & 0x80) ? s->height - 1 - s->y : s->y;
        s->gram[y][x] = (s->high << 8) | byte;
        if (++s->x > s->x1) {
            s->x = s->x0;
            if (++s->y > s->y1) {
                s->y = s->y0;
                trace_window(s);
            }
        }
        break;
    default:
        break;
    }
}

static void panel_pin(void *opaque, int pin, int level)
{
    ST7789T3State *s = opaque;
    bool old = s->pin[pin];
    s->pin[pin] = level != 0;
    if (pin == RESX && !level) {
        panel_reset(s, true);
    }
    if (pin == CS && level) {
        /* Serial break discards bits, not already received parameter bytes. */
        s->shift = s->bits = 0;
    }
    if (pin != SCL || old || !level || s->pin[CS] || !s->pin[RESX]) {
        return;
    }
    s->shift = (s->shift << 1) | s->pin[SDA];
    if (++s->bits == 8) {
        uint8_t byte = s->shift;
        s->bits = s->shift = 0;
        /* DC is sampled with the eighth rising SCL, not the first. */
        panel_byte(s, byte, s->pin[DC]);
    }
}

uint16_t st7789t3_pixel(ST7789T3State *s, unsigned x, unsigned y,
                      bool visible)
{
    if (x >= s->width || y >= s->height ||
        (visible && (!s->pin[BACKLIGHT] || s->sleep_in || !s->display_on))) {
        return 0;
    }
    /* Logical scan output, not glass optics: no universal inversion/BGR XOR. */
    return s->gram[y][x];
}

unsigned st7789t3_width(ST7789T3State *s)
{
    return s->width;
}

unsigned st7789t3_height(ST7789T3State *s)
{
    return s->height;
}

uint32_t st7789t3_control_state(ST7789T3State *s)
{
    return (s->madctl << 16) | (s->colmod << 8) | s->sleep_in |
           (s->display_on << 1) | (s->inversion_on << 2);
}

uint32_t st7789t3_command_disposition(ST7789T3State *s)
{
    return s->disposition;
}

bool st7789t3_byte_ready(ST7789T3State *s)
{
    return !s->bits && s->pin[SCL] && !s->pin[CS] && s->pin[RESX];
}

uint64_t st7789t3_byte_transfers(ST7789T3State *s)
{
    return s->byte_transfers;
}

/* GPIO CS/DC/reset remain authoritative, just as in QEMU's SSD0323.
 * The controller calls this only at the original eighth sampling edge.
 */
static uint32_t panel_transfer(SSIPeripheral *dev, uint32_t value)
{
    ST7789T3State *s = ST7789T3(dev);

    assert(st7789t3_byte_ready(s));
    panel_byte(s, value, s->pin[DC]);
    s->pin[SDA] = value & 1;
    s->byte_transfers++;
    return 0; /* The panel has no connected serial return wire. */
}

static void panel_realize(SSIPeripheral *dev, Error **errp)
{
    ST7789T3State *s = ST7789T3(dev);

    if (!s->width || !s->height || s->width > ST7789T3_MAX_WIDTH ||
        s->height > ST7789T3_MAX_HEIGHT) {
        error_setg(errp, "st7789t3 geometry must be 1..%ux1..%u",
                   ST7789T3_MAX_WIDTH, ST7789T3_MAX_HEIGHT);
        return;
    }
    panel_reset(s, true);
}

static const Property panel_properties[] = {
    DEFINE_PROP_UINT32("columns", ST7789T3State, width, ST7789T3_WIDTH),
    DEFINE_PROP_UINT32("rows", ST7789T3State, height, ST7789T3_HEIGHT),
};

static void panel_class_init(ObjectClass *oc, const void *data)
{
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(oc);

    sc->realize = panel_realize;
    sc->transfer = panel_transfer;
    sc->cs_polarity = SSI_CS_NONE;
    device_class_set_props(DEVICE_CLASS(oc), panel_properties);
}

/* Named single-pin inputs all receive n=0; bind the electrical pin here. */
#define PANEL_INPUT(name, index) \
    static void panel_##name(void *opaque, int n, int level) \
    { \
        panel_pin(opaque, index, level); \
    }
PANEL_INPUT(scl, SCL)
PANEL_INPUT(sda, SDA)
PANEL_INPUT(dc, DC)
PANEL_INPUT(cs, CS)
PANEL_INPUT(resx, RESX)
PANEL_INPUT(backlight, BACKLIGHT)

/* Read-only view of the backlight input, for host-side observation. */
static bool panel_get_backlight(Object *obj, Error **errp)
{
    return ST7789T3(obj)->pin[BACKLIGHT];
}

static void panel_init(Object *obj)
{
    ST7789T3State *s = ST7789T3(obj);
    static const char *const names[PIN_COUNT] = {
        "scl", "sda", "dc", "cs", "resx", "backlight"
    };
    static qemu_irq_handler const handlers[PIN_COUNT] = {
        panel_scl, panel_sda, panel_dc, panel_cs, panel_resx, panel_backlight
    };
    for (int i = 0; i < PIN_COUNT; i++) {
        qdev_init_gpio_in_named(DEVICE(s), handlers[i], names[i], 1);
    }
    object_property_add_bool(obj, "backlight-input", panel_get_backlight, NULL);
    s->pin[CS] = s->pin[RESX] = true;
    panel_reset(s, true);
}

static const TypeInfo panel_type = {
    .name = TYPE_ST7789T3,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(ST7789T3State),
    .instance_init = panel_init,
    .class_init = panel_class_init,
};

static void panel_register(void)
{
    type_register_static(&panel_type);
}
type_init(panel_register)
