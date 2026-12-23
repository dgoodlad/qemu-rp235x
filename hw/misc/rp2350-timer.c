/*
 * RP2350 tick-driven counter and four functional alarm/IRQ channels.
 * Contract: datasheet release 8 section 12.8 and pinned timer.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"

#define TYPE_RP2350_TIMER "rp2350-timer"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Timer, RP2350_TIMER)

struct RP2350Timer {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *tick, *sys;
    uint64_t count;
    int64_t epoch;
    uint32_t low_write, high_read;
    QEMUTimer *event;
    qemu_irq irq[4];
    uint32_t alarm[4], armed, intr, inte, intf;
    int64_t deadline[4];
    bool latched, paused, locked, held_reset, sys_enabled;
};

static uint64_t timer_count(RP2350Timer *s)
{
    return s->count + (s->paused || s->held_reset || !s->sys_enabled ? 0 :
        clock_ns_to_ticks(s->tick,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch));
}

static void timer_sync(RP2350Timer *s)
{
    s->count = timer_count(s);
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void timer_irqs(RP2350Timer *s)
{
    uint32_t status = (s->intr & s->inte) | s->intf;

    for (unsigned n = 0; n < 4; n++) {
        qemu_set_irq(s->irq[n], !!(status & (1u << n)));
    }
}

static void timer_expire(RP2350Timer *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->sys_enabled) {
        return;
    }
    for (unsigned n = 0; n < 4; n++) {
        if ((s->armed & (1u << n)) && s->deadline[n] <= now) {
            s->armed &= ~(1u << n);
            s->intr |= 1u << n;
        }
    }
    timer_irqs(s);
}

static void timer_schedule(RP2350Timer *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), next = INT64_MAX;
    uint64_t elapsed = clock_ns_to_ticks(s->tick, now - s->epoch);
    uint32_t low = timer_count(s);

    timer_del(s->event);
    for (unsigned n = 0; n < 4; n++) {
        s->deadline[n] = INT64_MAX;
        if (!(s->armed & (1u << n)) || s->held_reset || !s->sys_enabled) {
            continue;
        }
        if (s->alarm[n] == low) {
            /* Equality does not require another counter tick. */
            s->deadline[n] = now;
            next = now;
        } else if (!s->paused && clock_get(s->tick)) {
            uint64_t ticks = elapsed + (uint32_t)(s->alarm[n] - low);
            int64_t ns = clock_ticks_to_ns(s->tick, ticks);

            /* Round up: never fire a tick early due to Q32 period truncation. */
            if (clock_ns_to_ticks(s->tick, ns) < ticks) {
                ns++;
            }
            s->deadline[n] = MAX(now, s->epoch + ns);
            next = MIN(next, s->deadline[n]);
        }
    }
    if (next != INT64_MAX) {
        timer_mod_ns(s->event, next);
    }
}

static void timer_event(void *opaque)
{
    RP2350Timer *s = opaque;

    timer_expire(s);
    timer_schedule(s);
}

static void timer_clock(void *opaque, ClockEvent event)
{
    RP2350Timer *s = opaque;

    if (event == ClockPreUpdate) {
        /* Preserve elapsed old-rate ticks and any already-due alarm. */
        timer_expire(s);
        timer_sync(s);
    } else {
        timer_schedule(s);
    }
}

static void timer_sys_clock(void *opaque, ClockEvent event)
{
    RP2350Timer *s = opaque;
    bool enabled = clock_is_enabled(s->sys);

    if (enabled != s->sys_enabled) {
        /* Ticks are a timebase, not register clocks (§8.5.1). Account the old
         * enabled state before changing it, retaining whole ticks only as for
         * other counter transitions. No gated-time catchup or phase oracle.
         * Nonzero SYS frequency changes must not disturb the tick epoch. */
        timer_expire(s);
        timer_sync(s);
        s->sys_enabled = enabled;
        timer_schedule(s);
    }
}

static MemTxResult timer_read(void *opaque, hwaddr offset, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350Timer *s = opaque;
    uint64_t count = timer_count(s);

    if (s->held_reset) {
        return MEMTX_DECODE_ERROR;
    }
    if (offset >= 0x1000) {
        /* Only alarm/IRQ aliases below have an established contract. */
        if ((offset & 0xfff) < 0x10 || (offset & 0xfff) > 0x20) {
            if ((offset & 0xfff) < 0x3c || (offset & 0xfff) > 0x48) {
                return MEMTX_DECODE_ERROR;
            }
        }
        offset &= 0xfff;
    }
    switch (offset) {
    case 8:
        *data = s->latched ? s->high_read : count >> 32;
        s->latched = false;
        break;
    case 12:
        *data = (uint32_t)count;
        s->high_read = count >> 32;
        s->latched = true;
        break;
    case 0x10:
    case 0x14:
    case 0x18:
    case 0x1c:
        *data = s->alarm[(offset - 0x10) / 4];
        break;
    case 0x20:
        *data = s->armed;
        break;
    case 0x24:
        *data = count >> 32;
        break;
    case 0x28:
        *data = (uint32_t)count;
        break;
    case 0x30:
        *data = s->paused;
        break;
    case 0x34:
        *data = s->locked;
        break;
    case 0x38:
        *data = 0; /* Tick source only; system-clock source unsupported. */
        break;
    case 0x3c: *data = s->intr; break;
    case 0x40: *data = s->inte; break;
    case 0x44: *data = s->intf; break;
    case 0x48: *data = (s->intr & s->inte) | s->intf; break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult timer_write(void *opaque, hwaddr offset, uint64_t data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350Timer *s = opaque;
    unsigned reg = offset & 0xfff;

    if (s->held_reset) {
        return MEMTX_DECODE_ERROR;
    }
    /* Counter aliases, debug pause and the system-clock source stay unsupported. */
    if (!((reg >= 0x10 && reg <= 0x20) || (reg >= 0x3c && reg <= 0x44)) &&
        (offset >= 0x1000 || (reg != 0 && reg != 4 && reg != 0x30 &&
                                    reg != 0x34 && reg != 0x38))) {
        return MEMTX_DECODE_ERROR;
    }
    if (s->locked) {
        return MEMTX_OK;
    }
    timer_expire(s);
    if ((reg >= 0x10 && reg <= 0x1c) || reg == 0x40 || reg == 0x44) {
        uint32_t *value = reg == 0x40 ? &s->inte : reg == 0x44 ? &s->intf :
                                       &s->alarm[(reg - 0x10) / 4];

        data &= reg >= 0x40 ? 15 : UINT32_MAX;
        data = offset < 0x1000 ? data : offset < 0x2000 ? *value ^ data :
               offset < 0x3000 ? *value | data : *value & ~data;
        *value = data;
        if (reg < 0x20) {
            s->armed |= 1u << ((reg - 0x10) / 4);
        }
    } else {
        switch (reg) {
        case 0:
            s->count = (data << 32) | s->low_write;
            s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            break;
        case 4:
            s->low_write = data;
            break;
        case 0x30:
            if (s->paused != (data & 1)) {
                timer_sync(s);
                s->paused = data & 1;
            }
            break;
        case 0x34:
            s->locked = data & 1;
            break;
        case 0x38:
            if (data & 1) {
                return MEMTX_DECODE_ERROR;
            }
            break;
        case 0x20:
            s->armed &= ~data;
            break;
        case 0x3c:
            s->intr &= ~data;
            break;
        }
    }
    timer_irqs(s);
    timer_schedule(s);
    return MEMTX_OK;
}

static const MemoryRegionOps timer_ops = {
    .read_with_attrs = timer_read,
    .write_with_attrs = timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void timer_reset_input(void *opaque, int n, int level)
{
    RP2350Timer *s = opaque;

    if (s->held_reset == !!level) {
        return;
    }
    s->held_reset = level;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (level) {
        timer_del(s->event);
        s->count = s->low_write = s->high_read = 0;
        s->latched = s->paused = s->locked = false;
        memset(s->alarm, 0, sizeof(s->alarm));
        s->armed = s->intr = s->inte = s->intf = 0;
        timer_irqs(s);
    }
}

static void rp2350_timer_init(Object *obj)
{
    RP2350Timer *s = RP2350_TIMER(obj);

    s->event = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_event, s);
    s->tick = qdev_init_clock_in(DEVICE(s), "tick", timer_clock, s,
                                ClockPreUpdate | ClockUpdate);
    s->sys = qdev_init_clock_in(DEVICE(s), "sys", timer_sys_clock, s,
                               ClockUpdate);
    for (unsigned n = 0; n < 4; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[n]);
    }
    qdev_init_gpio_in_named(DEVICE(s), timer_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &timer_ops, s, TYPE_RP2350_TIMER, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void timer_finalize(Object *obj)
{
    timer_free(RP2350_TIMER(obj)->event);
}

static void timer_realize(DeviceState *dev, Error **errp)
{
    RP2350Timer *s = RP2350_TIMER(dev);

    s->sys_enabled = clock_is_enabled(s->sys);
}

static void timer_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->realize = timer_realize;
}

static const TypeInfo timer_info = {
    .name = TYPE_RP2350_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Timer),
    .instance_init = rp2350_timer_init,
    .instance_finalize = timer_finalize,
    .class_init = timer_class_init,
};

static void timer_register_types(void)
{
    type_register_static(&timer_info);
}

type_init(timer_register_types)
