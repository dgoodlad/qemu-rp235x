/*
 * RP2350 six independent tick timebases (PROC0/1, TIMER0/1, WATCHDOG, RISCV).
 * Contract: datasheet release 8 section 8.5 and pinned ticks.h.
 * Clock-period abstraction only; countdown/edge phase is not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"

#define TYPE_RP2350_TICKS "rp2350-ticks"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Ticks, RP2350_TICKS)

struct RP2350Ticks {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *ref, *out[6];
    uint16_t cycles[6];
    bool enabled[6];
};

static void ticks_update(void *opaque, ClockEvent event)
{
    RP2350Ticks *s = opaque;
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->out); i++) {
        uint64_t period = s->enabled[i] ? clock_get(s->ref) * s->cycles[i] : 0;

        if (clock_set(s->out[i], period)) {
            clock_propagate(s->out[i]);
        }
    }
}

static MemTxResult ticks_read(void *opaque, hwaddr offset, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350Ticks *s = opaque;
    unsigned reg = offset & 0xfff, n = reg / 12;

    if (n >= ARRAY_SIZE(s->out)) {
        return MEMTX_DECODE_ERROR;
    }
    switch (reg % 12) {
    case 0:
        *data = s->enabled[n] | (clock_get(s->out[n]) ? 2 : 0);
        return MEMTX_OK;
    case 4:
        *data = s->cycles[n];
        return MEMTX_OK;
    default: /* COUNT requires edge-phase behavior, not invented readback. */
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult ticks_write(void *opaque, hwaddr offset, uint64_t data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350Ticks *s = opaque;
    unsigned reg = offset & 0xfff, n = reg / 12;
    uint32_t old, next;

    if (n >= ARRAY_SIZE(s->out) || reg % 12 == 8) {
        return MEMTX_DECODE_ERROR;
    }
    old = reg % 12 ? s->cycles[n] : s->enabled[n];
    data &= reg % 12 ? 0x1ff : 1;
    next = offset < 0x1000 ? data : offset < 0x2000 ? old ^ data :
           offset < 0x3000 ? old | data : old & ~data;
    switch (reg % 12) {
    case 0:
        /* Zero-cycle enable behavior is not specified by this contract. */
        if ((next & 1) && !s->cycles[n]) {
            return MEMTX_DECODE_ERROR;
        }
        s->enabled[n] = next & 1;
        break;
    case 4:
        /* Datasheet requires stopping before changing CYCLES. */
        if (s->enabled[n] && next != s->cycles[n]) {
            return MEMTX_DECODE_ERROR;
        }
        s->cycles[n] = next;
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    ticks_update(s, ClockUpdate);
    return MEMTX_OK;
}

static const MemoryRegionOps ticks_ops = {
    .read_with_attrs = ticks_read,
    .write_with_attrs = ticks_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void ticks_reset(Object *obj, ResetType type)
{
    RP2350Ticks *s = RP2350_TICKS(obj);

    memset(s->cycles, 0, sizeof(s->cycles));
    memset(s->enabled, 0, sizeof(s->enabled));
    ticks_update(s, ClockUpdate);
}

static void ticks_init(Object *obj)
{
    RP2350Ticks *s = RP2350_TICKS(obj);
    unsigned i;

    s->ref = qdev_init_clock_in(DEVICE(s), "ref", ticks_update, s, ClockUpdate);
    for (i = 0; i < ARRAY_SIZE(s->out); i++) {
        g_autofree char *name = g_strdup_printf("tick%u", i);

        s->out[i] = qdev_init_clock_out(DEVICE(s), name);
    }
    memory_region_init_io(&s->mmio, obj, &ticks_ops, s, TYPE_RP2350_TICKS, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void ticks_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = ticks_reset;
}

static const TypeInfo ticks_info = {
    .name = TYPE_RP2350_TICKS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Ticks),
    .instance_init = ticks_init,
    .class_init = ticks_class_init,
};

static void ticks_register_types(void)
{
    type_register_static(&ticks_info);
}

type_init(ticks_register_types)
