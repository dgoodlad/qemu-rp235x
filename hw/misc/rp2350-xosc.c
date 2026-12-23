/*
 * RP2350 XOSC enable/startup clock model; pinned xosc.h, datasheet 8.2.
 * Crystal frequency is the board input; analog settling/jitter are not modeled.
 * Accurate STABLE follows XOSC_STARTUP_OFFSET + DELAY*256(*4) crystal cycles.
 * COUNT and dormant entry require additional behavior and reject explicitly.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"

#define TYPE_RP2350_XOSC "rp2350-xosc"
/* A2 measurement, warm crystal, DELAY282: STABLE rose 49-57 us after
 * DELAY*256 cycles. 600 cycles is 50 us at 12 MHz; scaling with the crystal
 * and not with X4, and any cold-start difference, are unmeasured. */
#define XOSC_STARTUP_OFFSET 600
OBJECT_DECLARE_SIMPLE_TYPE(RP2350XOSC, RP2350_XOSC)

struct RP2350XOSC {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *xin, *out;
    QEMUTimer *timer;
    uint32_t ctrl, startup;
    bool enabled, stable, badwrite;
    bool quick_mode;
};

static void xosc_update(void *opaque, ClockEvent event)
{
    RP2350XOSC *s = opaque;

    if (!s->enabled || !clock_get(s->xin)) {
        timer_del(s->timer);
        s->stable = false;
    } else if (s->quick_mode) {
        s->stable = true;
    } else if (!s->stable && !timer_pending(s->timer)) {
        unsigned ticks = XOSC_STARTUP_OFFSET + (s->startup & 0x3fff) * 256 *
                         ((s->startup & 0x100000) ? 4 : 1);

        timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     MAX(1, clock_ticks_to_ns(s->xin, ticks)));
    }
    if (clock_set(s->out, s->stable ? clock_get(s->xin) : 0)) {
        clock_propagate(s->out);
    }
}

static void xosc_stable(void *opaque)
{
    RP2350XOSC *s = opaque;

    s->stable = true;
    xosc_update(s, ClockUpdate);
}

static MemTxResult xosc_read(void *opaque, hwaddr offset, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350XOSC *s = opaque;

    switch (offset & 0xfff) {
    case 0: *data = s->ctrl; break;
    case 4:
        *data = (s->stable ? 0x80000000 : 0) |
                (s->badwrite ? 0x1000000 : 0) |
                (s->enabled ? 0x1000 : 0) | (s->ctrl & 3);
        break;
    case 8: *data = 0x77616b65; break;
    case 12: *data = s->startup; break;
    default: return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult xosc_write(void *opaque, hwaddr offset, uint64_t data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350XOSC *s = opaque;
    uint32_t old, next;

    switch (offset & 0xfff) {
    case 0: old = s->ctrl; break;
    case 4:
        /* BADWRITE is W1C, including its atomic aliases. */
        if (data & 0x1000000) {
            s->badwrite = false;
        }
        return MEMTX_OK;
    case 8:
        return data == 0x77616b65 ? MEMTX_OK : MEMTX_DECODE_ERROR;
    case 12: old = s->startup; break;
    default: return MEMTX_DECODE_ERROR;
    }
    next = offset < 0x1000 ? data : offset < 0x2000 ? old ^ data :
           offset < 0x3000 ? old | data : old & ~data;
    if ((offset & 0xfff) == 12) {
        s->startup = next & 0x103fff;
    } else {
        unsigned range = next & 0xfff, enable = (next >> 12) & 0xfff;

        if (range >= 0xaa0 && range <= 0xaa3) {
            s->ctrl = (s->ctrl & ~0xfff) | range;
        } else {
            s->badwrite = true;
        }
        if (enable == 0xfab || enable == 0xd1e) {
            s->ctrl = (s->ctrl & 0xfff) | (enable << 12);
            s->enabled = enable == 0xfab;
        } else {
            s->badwrite = true;
        }
    }
    xosc_update(s, ClockUpdate);
    return MEMTX_OK;
}

static const MemoryRegionOps xosc_ops = {
    .read_with_attrs = xosc_read,
    .write_with_attrs = xosc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void xosc_reset(Object *obj, ResetType type)
{
    RP2350XOSC *s = RP2350_XOSC(obj);

    timer_del(s->timer);
    s->ctrl = s->startup = 0;
    s->enabled = s->stable = s->badwrite = false;
    xosc_update(s, ClockUpdate);
}

static void xosc_init(Object *obj)
{
    RP2350XOSC *s = RP2350_XOSC(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, xosc_stable, s);
    s->xin = qdev_init_clock_in(DEVICE(s), "xin", xosc_update, s, ClockUpdate);
    s->out = qdev_init_clock_out(DEVICE(s), "out");
    memory_region_init_io(&s->mmio, obj, &xosc_ops, s, TYPE_RP2350_XOSC, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void xosc_finalize(Object *obj)
{
    timer_free(RP2350_XOSC(obj)->timer);
}

static const Property xosc_props[] = {
    DEFINE_PROP_BOOL("quick-mode", RP2350XOSC, quick_mode, false),
};

static void xosc_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = xosc_reset;
    device_class_set_props(DEVICE_CLASS(oc), xosc_props);
}

static const TypeInfo xosc_info = {
    .name = TYPE_RP2350_XOSC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350XOSC),
    .instance_init = xosc_init,
    .instance_finalize = xosc_finalize,
    .class_init = xosc_class_init,
};

static void xosc_register_types(void)
{
    type_register_static(&xosc_info);
}

type_init(xosc_register_types)
