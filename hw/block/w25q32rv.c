/*
 * Read-only W25Q32RV-JQ protocol subset, not a complete flash model.
 * Winbond Revision F, November 4 2026: sections5.1, 7.1 and the Read Data,
 * Read JEDEC ID, Enter/Exit QPI and Reset instruction descriptions.
 * Exclusions: docs/specs/rp2350-xip.rst.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/block/block.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/hw-error.h"
#include "hw/misc/rp2350-xip-image.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "qapi/error.h"

#define TYPE_W25Q32RV_RO "w25q32rv-jq-ro"
OBJECT_DECLARE_SIMPLE_TYPE(W25Q32RV, W25Q32RV_RO)

enum { COMMAND, ADDRESS, MODE, DUMMY, READ, CONTROL };

struct W25Q32RV {
    SSIPeripheral parent;
    BlockBackend *blk;
    uint8_t *image;
    bool qpi, reset_enable;
    unsigned phase, bits, total_bits, address_bytes, read_bytes, dummy_clocks;
    uint8_t shift, command;
    uint32_t address;
    int64_t reset_until;
};

bool rp2350_flash_image(DeviceState *dev, uint32_t address,
                        uint8_t *destination, unsigned length)
{
    W25Q32RV *s = (W25Q32RV *)object_dynamic_cast(OBJECT(dev), TYPE_W25Q32RV_RO);

    /* Admission can run during translation, where reading icount time is
     * forbidden. Stay checked until a serial transaction observes tRST over.
     */
    if (!s || !s->image || s->reset_until) {
        return false;
    }
    /* The supported flash is immutable after realize: no program/erase path
     * or external backend reload. Copy its loaded image, not the block file.
     * QPI/serial protocol is deliberately outside the fast-path contract.
     */
    while (destination && length) {
        unsigned offset = address & (4 * MiB - 1);
        unsigned n = MIN(length, 4 * MiB - offset);

        memcpy(destination, s->image + offset, n);
        destination += n;
        address += n;
        length -= n;
    }
    return true;
}

static void rv_begin(W25Q32RV *s)
{
    s->phase = COMMAND;
    s->bits = s->total_bits = s->address_bytes = s->read_bytes = 0;
    s->dummy_clocks = 0;
    s->shift = s->command = 0;
    s->address = 0;
}

static int rv_cs(SSIPeripheral *dev, bool high)
{
    W25Q32RV *s = W25Q32RV_RO(dev);

    /* Control instructions take effect at CS rising, not after a prefix. */
    if (high && s->phase == CONTROL && s->total_bits == 8) {
        bool enabled = s->reset_enable;

        s->reset_enable = s->command == 0x66;
        switch (s->command) {
        case 0x38:
            s->qpi = true; /* JQ ordering option has factory QE=1. */
            break;
        case 0xff:
            s->qpi = false;
            break;
        case 0x99:
            if (enabled) {
                s->qpi = false;
                s->reset_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 30000;
            }
            break;
        }
    }
    rv_begin(s); /* Incomplete opcodes never leak across CS boundaries. */
    return 0;
}

static void rv_command(W25Q32RV *s)
{
    s->command = s->shift;
    /* Only 99 immediately after 66 may consume reset enable. */
    if (s->command != 0x99) {
        s->reset_enable = false;
    }
    switch (s->command) {
    case 0x03:
    case 0x0b:
    case 0x3b:
    case 0x6b:
    case 0xbb:
    case 0xeb:
        if (s->qpi) {
            hw_error("w25q32rv-jq-ro: QPI memory reads unsupported");
        }
        s->phase = ADDRESS;
        break;
    case 0x9f:
    case 0x05:
    case 0x35:
        s->phase = READ;
        break;
    case 0x38:
        if (s->qpi) {
            hw_error("w25q32rv-jq-ro: ENTER QPI in QPI mode unsupported");
        }
        /* fall through */
    case 0x66:
    case 0x99:
    case 0xff:
        /*
         * FF is also the documented SPI continuous-read recovery pattern.
         * This subset never enters continuous-read mode. Extra FF clocks
         * consume clocks without interpreting a second instruction.
         */
        s->phase = CONTROL;
        break;
    default:
        /*
         * Stop visibly rather than accepting unimplemented commands. In
         * particular, complete F5 is not Winbond's QPI-exit instruction.
         */
        hw_error("w25q32rv-jq-ro: unsupported %s opcode %02x",
                 s->qpi ? "QPI" : "SPI", s->command);
    }
}

static uint8_t rv_cycle(SSIPeripheral *dev, uint8_t data, uint8_t oe,
                       uint8_t *device_oe)
{
    W25Q32RV *s = W25Q32RV_RO(dev);
    unsigned width = s->qpi ? 4 : 1;
    unsigned mask;
    uint8_t result = 0;

    if (s->phase != COMMAND && s->phase != CONTROL) {
        if (s->command == 0xbb ||
            (s->phase == READ && s->command == 0x3b)) {
            width = 2;
        } else if (s->command == 0xeb ||
                   (s->phase == READ && s->command == 0x6b)) {
            width = 4;
        }
    }
    mask = (1 << width) - 1;
    *device_oe = 0;
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->reset_until) {
        return 0; /* Datasheet: no instructions accepted during tRST. */
    }
    s->reset_until = 0;
    /* Saturate; arbitrarily long recovery clocks cannot wrap this counter. */
    s->total_bits = MIN(s->total_bits + width, 16);
    if (s->phase == DUMMY) {
        if (!--s->dummy_clocks) {
            s->phase = READ;
        }
        return 0;
    }
    if (s->phase == READ) {
        static const uint8_t id[] = {0xef, 0x40, 0x16};
        uint8_t byte;

        if (s->command == 0x03 || s->command == 0x0b ||
            s->command == 0x3b || s->command == 0x6b ||
            s->command == 0xbb || s->command == 0xeb) {
            byte = s->image[s->address];
        } else if (s->command == 0x35) {
            byte = 2; /* Fixed JQ factory QE; no status writes supported. */
        } else if (s->command == 0x05) {
            byte = 0; /* Read-only, idle, no WEL/protection fixture. */
        } else {
            if (s->read_bytes >= ARRAY_SIZE(id)) {
                hw_error("w25q32rv-jq-ro: extended JEDEC output unsupported");
            }
            byte = id[s->read_bytes];
        }
        *device_oe = width == 1 ? 2 : mask;
        if (oe & *device_oe) {
            hw_error("w25q32rv-jq-ro: read bus contention unsupported");
        }
        result = (byte >> (8 - width - s->bits)) & mask;
        if (width == 1) {
            result <<= 1; /* Standard SPI output is DO/IO1, not DI/IO0. */
        }
        s->bits += width;
        if (s->bits == 8) {
            s->bits = 0;
            if (s->command != 0x05 && s->command != 0x35 &&
                s->command != 0x9f) {
                s->address = (s->address + 1) & (4 * MiB - 1);
            } else if (s->command == 0x9f) {
                s->read_bytes++;
            }
        }
        return result;
    }
    if (s->phase == CONTROL) {
        return 0;
    }
    if ((oe & mask) != mask) {
        hw_error("w25q32rv-jq-ro: undriven command/address pins unsupported");
    }
    s->shift = (s->shift << width) | (data & mask);
    s->bits += width;
    if (s->bits == 8) {
        s->bits = 0;
        if (s->phase == COMMAND) {
            rv_command(s);
        } else if (s->phase == MODE) {
            if ((s->shift & 0x30) == 0x20) {
                hw_error("w25q32rv-jq-ro: continuous read unsupported");
            }
            /* EB default six clocks include two mode clocks, then four
             * dummy clocks. BB has only its four mode clocks (table2). */
            s->dummy_clocks = s->command == 0xeb ? 4 : 0;
            s->phase = s->dummy_clocks ? DUMMY : READ;
        } else {
            s->address = ((s->address << 8) | s->shift) & (4 * MiB - 1);
            if (++s->address_bytes == 3) {
                s->dummy_clocks = s->command == 0x0b ||
                                  s->command == 0x3b ||
                                  s->command == 0x6b ? 8 : 0;
                s->phase = s->command == 0xbb || s->command == 0xeb ? MODE :
                           s->dummy_clocks ? DUMMY : READ;
            }
        }
        s->shift = 0;
    }
    return 0;
}

static uint32_t rv_legacy(SSIPeripheral *dev, uint32_t value)
{
    hw_error("w25q32rv-jq-ro requires the opt-in SSI cycle interface");
}

static void rv_reset(DeviceState *dev)
{
    W25Q32RV *s = W25Q32RV_RO(dev);

    s->qpi = s->reset_enable = false;
    s->reset_until = 0;
    rv_begin(s);
}

static void rv_realize(SSIPeripheral *dev, Error **errp)
{
    W25Q32RV *s = W25Q32RV_RO(dev);

    if (!s->blk) {
        error_setg(errp, TYPE_W25Q32RV_RO " requires a 4 MiB image");
        return;
    }
    if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ,
                     BLK_PERM_ALL, errp) < 0) {
        return;
    }
    s->image = g_malloc(4 * MiB);
    blk_check_size_and_read_all(s->blk, DEVICE(s), s->image, 4 * MiB, errp);
}

static void rv_finalize(Object *obj)
{
    g_free(W25Q32RV_RO(obj)->image);
}

static const VMStateDescription rv_vmstate = {
    .name = TYPE_W25Q32RV_RO,
    .unmigratable = true,
};

static const Property rv_properties[] = {
    DEFINE_PROP_DRIVE("drive", W25Q32RV, blk),
};

static void rv_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(oc);

    k->realize = rv_realize;
    k->transfer = rv_legacy;
    k->transfer_cycle = rv_cycle;
    k->set_cs = rv_cs;
    k->cs_polarity = SSI_CS_LOW;
    dc->vmsd = &rv_vmstate;
    device_class_set_legacy_reset(dc, rv_reset);
    device_class_set_props(dc, rv_properties);
}

static const TypeInfo rv_info = {
    .name = TYPE_W25Q32RV_RO,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(W25Q32RV),
    .class_init = rv_class_init,
    .instance_finalize = rv_finalize,
};

static void rv_register_types(void)
{
    type_register_static(&rv_info);
}

type_init(rv_register_types)
