/*
 * RP2350 enabled-ROSC initialization; frequency is a nominal fixture input.
 * Contract: datasheet release 8 section 8.3, tables638--643; SDK rosc.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"

#define TYPE_RP2350_ROSC "rp2350-rosc"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Rosc, RP2350_ROSC)

struct RP2350Rosc {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *source, *out;
    unsigned divisor;
    uint32_t ctrl, freq[2], seed;
};

static void rosc_update(void *opaque, ClockEvent event)
{
    RP2350Rosc *s = opaque;

    if (clock_set(s->out, clock_get(s->source) * s->divisor)) {
        clock_propagate(s->out);
    }
}

static MemTxResult rosc_read(void *opaque, hwaddr offset, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350Rosc *s = opaque;

    if (offset == 0) {
        *data = s->ctrl;
        return MEMTX_OK;
    }
    if (offset == 4 || offset == 8) {
        *data = s->freq[offset / 4 - 1];
        return MEMTX_OK;
    }
    if (offset == 0xc) {
        /* Seed latch only: no claim of a running analog drive randomizer. */
        *data = s->seed;
        return MEMTX_OK;
    }
    /* DIV readback encoding is not qualified; the ROM only writes it. */
    qemu_log_mask(LOG_UNIMP, "rp2350-rosc: unsupported read at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static MemTxResult rosc_write(void *opaque, hwaddr offset, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350Rosc *s = opaque;

    if (offset == 0) {
        uint32_t next = data & 0xffffff;

        /*
         * Retain the enabled reset encoding, or initialize LOW/MEDIUM.
         * Range is a register latch, not an analog frequency calibration;
         * the explicit fixture source remains the clock authority.
         */
        if (next != s->ctrl && next != 0x00fabfa4 && next != 0x00fabfa5) {
            return MEMTX_DECODE_ERROR;
        }
        s->ctrl = next;
        return MEMTX_OK;
    }
    if (offset == 4 || offset == 8) {
        /*
         * Zero-drive initialization only. Bad-password effects and nonzero
         * drive tuning remain unsupported, rather than guessed clock changes.
         * RANDOM bits are stored; the fixture has no running drive randomizer.
         */
        if ((data >> 16) != 0x9696 || (data & 0x7777)) {
            return MEMTX_DECODE_ERROR;
        }
        s->freq[offset / 4 - 1] =
            data & (offset == 4 ? 0xffff77ff : 0xffff7777);
        return MEMTX_OK;
    }
    if (offset == 0xc) {
        /* The fixture clock source is nominal; analog jitter is excluded. */
        s->seed = data;
        return MEMTX_OK;
    }
    if (offset == 0x14) {
        /* Upper 16 bits are reserved; bad password or zero means /256. */
        s->divisor = (data & 0xff00) == 0xaa00 && (data & 0xff) ?
                     data & 0xff : 256;
        rosc_update(s, ClockUpdate);
        return MEMTX_OK;
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-rosc: unsupported write at 0x%"
                  HWADDR_PRIx " value 0x%08" PRIx64 "\n", offset, data);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps rosc_ops = {
    .read_with_attrs = rosc_read,
    .write_with_attrs = rosc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rosc_reset(Object *obj, ResetType type)
{
    RP2350Rosc *s = RP2350_ROSC(obj);

    s->divisor = 32;
    s->ctrl = 0x00fabaa0; /* Enabled fixture; FREQ_RANGE reset encoding. */
    s->freq[0] = 0x88;
    s->freq[1] = 0;
    s->seed = 0x3f04b16d;
    rosc_update(s, ClockUpdate);
}

static void rosc_init(Object *obj)
{
    RP2350Rosc *s = RP2350_ROSC(obj);

    s->divisor = 32;
    s->source = qdev_init_clock_in(DEVICE(s), "source", rosc_update, s,
                                  ClockUpdate);
    s->out = qdev_init_clock_out(DEVICE(s), "out");
    memory_region_init_io(&s->mmio, obj, &rosc_ops, s,
                          TYPE_RP2350_ROSC, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void rosc_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = rosc_reset;
}

static const TypeInfo rosc_info = {
    .name = TYPE_RP2350_ROSC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Rosc),
    .instance_init = rosc_init,
    .class_init = rosc_class_init,
};

static void rosc_register_types(void)
{
    type_register_static(&rosc_info);
}

type_init(rosc_register_types)
