/*
 * RP2350 integer PLL functional clock model (datasheet 8.4; pinned pll.h).
 * Accurate lock is deferred by REFDIV * 600 reference periods: 50 us at
 * REFDIV1/12 MHz, from A2 measurement (48.6-51.6 us, both PLLs).
 * Scaling with REFDIV or the reference period is a model convention, not
 * measured; no claim about analog acquisition, jitter or glitch timing.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"

#define TYPE_RP2350_PLL "rp2350-pll"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PLL, RP2350_PLL)

struct RP2350PLL {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *ref, *out;
    QEMUTimer *timer;
    uint32_t cs, pwr, fbdiv, prim;
    bool locked, lock_n, held;
    bool quick_mode;
};

static void pll_update(void *opaque, ClockEvent event)
{
    RP2350PLL *s = opaque;
    unsigned refdiv = s->cs & 63;
    unsigned post1 = (s->prim >> 16) & 7, post2 = (s->prim >> 12) & 7;
    uint64_t period = 0, hz = clock_get_hz(s->ref);
    bool running = !s->held && !(s->pwr & 0x21) && refdiv &&
                   s->fbdiv >= 16 && s->fbdiv <= 320 &&
                   hz / refdiv >= 5000000 && hz / refdiv <= 800000000 &&
                   hz * s->fbdiv / refdiv >= 750000000 &&
                   hz * s->fbdiv / refdiv <= 1600000000;

    if (!running) {
        timer_del(s->timer);
        s->lock_n |= s->locked;
        s->locked = false;
    } else if (s->quick_mode) {
        s->locked = true;
    } else if (!s->locked && !timer_pending(s->timer)) {
        timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     MAX(1, clock_ticks_to_ns(s->ref, refdiv * 600)));
    }
    if (!s->held && (s->cs & 0x100)) {
        period = clock_get(s->ref);
    } else if (s->locked && !(s->pwr & 8) && post1 && post2) {
        period = clock_get(s->ref) * refdiv * post1 * post2 / s->fbdiv;
    }
    if (clock_set(s->out, period)) {
        clock_propagate(s->out);
    }
}

static void pll_locked(void *opaque)
{
    RP2350PLL *s = opaque;

    s->locked = true;
    pll_update(s, ClockUpdate);
}

static void pll_ref_changed(void *opaque, ClockEvent event)
{
    RP2350PLL *s = opaque;

    timer_del(s->timer);
    s->lock_n |= s->locked;
    s->locked = false;
    pll_update(s, event);
}

static MemTxResult pll_read(void *opaque, hwaddr offset, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350PLL *s = opaque;

    switch (offset & 0xfff) {
    case 0:
        *data = s->cs | (s->locked ? 0x80000000 : 0) |
                (s->lock_n ? 0x40000000 : 0);
        break;
    case 4: *data = s->pwr; break;
    case 8: *data = s->fbdiv; break;
    case 12: *data = s->prim; break;
    default: return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult pll_write(void *opaque, hwaddr offset, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350PLL *s = opaque;
    uint32_t *reg, mask, next;
    bool retune;

    if (s->held) {
        /* A2 core0 SP silicon: FBDIV_INT=0x64 written while held is dropped
         * without a fault, not visible while held and not retained on release:
         * measured for PLL_USB and PLL_SYS. See
         * docs/specs/rp2350-measurements.rst. Other registers/values/aliases are unmeasured.
         */
        return MEMTX_OK;
    }
    switch (offset & 0xfff) {
    case 0:
        reg = &s->cs;
        mask = 0x13f;
        if (data & 0x40000000) {
            s->lock_n = false;
        }
        break;
    case 4: reg = &s->pwr; mask = 0x2d; break;
    case 8: reg = &s->fbdiv; mask = 0xfff; break;
    case 12: reg = &s->prim; mask = 0x77000; break;
    default: return MEMTX_DECODE_ERROR;
    }
    data &= mask;
    next = offset < 0x1000 ? data : offset < 0x2000 ? *reg ^ data :
           offset < 0x3000 ? *reg | data : *reg & ~data;
    retune = (reg == &s->cs && ((next ^ *reg) & 63)) ||
             (reg == &s->fbdiv && next != *reg);
    *reg = next;
    if (retune) {
        timer_del(s->timer);
        s->lock_n |= s->locked;
        s->locked = false;
    }
    pll_update(s, ClockUpdate);
    return MEMTX_OK;
}

static const MemoryRegionOps pll_ops = {
    .read_with_attrs = pll_read,
    .write_with_attrs = pll_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void pll_reset(Object *obj, ResetType type)
{
    RP2350PLL *s = RP2350_PLL(obj);

    timer_del(s->timer);
    s->cs = 1;
    s->pwr = 0x2d;
    s->fbdiv = 0;
    s->prim = 0x77000;
    s->locked = s->lock_n = false;
    pll_update(s, ClockUpdate);
}

static void pll_reset_input(void *opaque, int n, int level)
{
    RP2350PLL *s = opaque;

    s->held = level;
    if (level) {
        pll_reset(OBJECT(s), RESET_TYPE_COLD);
    }
    pll_update(s, ClockUpdate);
}

static void pll_init(Object *obj)
{
    RP2350PLL *s = RP2350_PLL(obj);

    s->held = true;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pll_locked, s);
    s->ref = qdev_init_clock_in(DEVICE(s), "ref", pll_ref_changed, s,
                               ClockUpdate);
    s->out = qdev_init_clock_out(DEVICE(s), "out");
    qdev_init_gpio_in_named(DEVICE(s), pll_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &pll_ops, s, TYPE_RP2350_PLL, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void pll_finalize(Object *obj)
{
    timer_free(RP2350_PLL(obj)->timer);
}

static const Property pll_props[] = {
    DEFINE_PROP_BOOL("quick-mode", RP2350PLL, quick_mode, false),
};

static void pll_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = pll_reset;
    device_class_set_props(DEVICE_CLASS(oc), pll_props);
}

static const TypeInfo pll_info = {
    .name = TYPE_RP2350_PLL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350PLL),
    .instance_init = pll_init,
    .instance_finalize = pll_finalize,
    .class_init = pll_class_init,
};

static void pll_register_types(void)
{
    type_register_static(&pll_info);
}

type_init(pll_register_types)
