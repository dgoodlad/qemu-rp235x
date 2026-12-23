/*
 * RP2350 tick-driven watchdog and reset events (sections 7 and 12.9).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/resettable.h"
#include "hw/misc/rp2350-reset.h"

#define TYPE_RP2350_WATCHDOG "rp2350-watchdog"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Watchdog, RP2350_WATCHDOG)

struct RP2350Watchdog {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint32_t scratch[8];
    uint32_t ctrl, count, reason;
    bool chip_reset;
    int64_t epoch;
    Clock *tick;
    QEMUTimer *event;
    qemu_irq reset;
};

static uint32_t watchdog_count(RP2350Watchdog *s)
{
    uint64_t elapsed = s->ctrl & (1u << 30) ?
        clock_ns_to_ticks(s->tick,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch) : 0;

    return elapsed >= s->count ? 0 : s->count - elapsed;
}

static void watchdog_fire(RP2350Watchdog *s, uint32_t reason)
{
    /* System and subsystem resets retain control/scratch. LOAD rearms. */
    timer_del(s->event);
    s->count = 0;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->reason = reason;
    qemu_irq_pulse(s->reset);
}

static void watchdog_sync(RP2350Watchdog *s)
{
    uint32_t count = watchdog_count(s);
    bool expired = s->count && !count && (s->ctrl & (1u << 30));

    s->count = count;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (expired) {
        /* A same-time clock/control update cannot cancel an already-due event. */
        watchdog_fire(s, 1);
    }
}

static void watchdog_schedule(RP2350Watchdog *s)
{
    timer_del(s->event);
    if ((s->ctrl & (1u << 30)) && s->count && clock_get(s->tick)) {
        int64_t ns = clock_ticks_to_ns(s->tick, s->count);

        if (clock_ns_to_ticks(s->tick, ns) < s->count) {
            ns++;
        }
        timer_mod_ns(s->event, s->epoch + ns);
    }
}

static void watchdog_event(void *opaque)
{
    watchdog_fire(opaque, 1);
}

static void watchdog_clock(void *opaque, ClockEvent event)
{
    RP2350Watchdog *s = opaque;

    if (event == ClockPreUpdate) {
        watchdog_sync(s);
    } else {
        watchdog_schedule(s);
    }
}

static MemTxResult watchdog_read(void *opaque, hwaddr offset, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    RP2350Watchdog *s = opaque;

    offset &= 0xfff;
    if (offset == 0) {
        *data = s->ctrl | watchdog_count(s);
    } else if (offset == 8) {
        *data = s->reason;
    } else if (offset >= 0xc && offset <= 0x28) {
        *data = s->scratch[(offset - 0xc) / 4];
    } else {
        qemu_log_mask(LOG_UNIMP, "rp2350-watchdog: read at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult watchdog_write(void *opaque, hwaddr offset, uint64_t data,
                                 unsigned size, MemTxAttrs attrs)
{
    RP2350Watchdog *s = opaque;
    unsigned alias = (offset >> 12) & 3;
    uint32_t next;
    uint32_t *word;

    offset &= 0xfff;
    if (offset == 0) {
        /* TIME is RO. The debug/JTAG pause bits are plain RW storage: no
         * debug halt inputs are modeled, so they never pause the count, but
         * a write that clears them (such as CTRL = 0 to disable the
         * watchdog) is accepted as on silicon.
         */
        data &= 0xc7000000;
        next = alias == 0 ? data : alias == 1 ? s->ctrl ^ data :
               alias == 2 ? s->ctrl | data : s->ctrl & ~data;
        if ((next & (1u << 30)) && !(s->ctrl & (1u << 30)) &&
            !s->count && !(next & (1u << 31))) {
            return MEMTX_DECODE_ERROR; /* Zero-at-enable is also unqualified. */
        }
        if (next == s->ctrl) {
            return MEMTX_OK; /* An idempotent write must not feed/rephase. */
        }
        watchdog_sync(s);
        s->ctrl = next & 0x47000000;
        if (next & (1u << 31)) {
            watchdog_fire(s, 2);
        } else {
            watchdog_schedule(s);
        }
        return MEMTX_OK;
    }
    if (offset == 4 && !alias) {
        /* Nonzero LOAD is the supported countdown profile. Zero while enabled
         * has no independently established immediate/next-tick contract here.
         */
        if (!(data & 0xffffff) && (s->ctrl & (1u << 30))) {
            return MEMTX_DECODE_ERROR;
        }
        watchdog_sync(s); /* Publish a due timeout before replacing its budget. */
        s->count = data & 0xffffff;
        s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        watchdog_schedule(s);
        return MEMTX_OK;
    }
    if (offset == 8) {
        return MEMTX_OK; /* REASON is read-only. */
    }
    if (offset < 0xc || offset > 0x28) {
        qemu_log_mask(LOG_UNIMP, "rp2350-watchdog: write at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    word = &s->scratch[(offset - 0xc) / 4];

    switch (alias) {
    case 0:
        *word = data;
        break;
    case 1:
        *word ^= data;
        break;
    case 2:
        *word |= data;
        break;
    case 3:
        *word &= ~data;
        break;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps watchdog_ops = {
    .read_with_attrs = watchdog_read,
    .write_with_attrs = watchdog_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void rp2350_watchdog_chip_reset(DeviceState *dev)
{
    RP2350_WATCHDOG(dev)->chip_reset = true;
}

static void watchdog_reset(Object *obj, ResetType type)
{
    RP2350Watchdog *s = RP2350_WATCHDOG(obj);

    if (s->chip_reset) {
        /*
         * Sections 7.3.1 and 12.9.5: a watchdog-triggered chip reset
         * loses scratch, unlike the debugger-style QTest reset.
         */
        memset(s->scratch, 0, sizeof(s->scratch));
        s->chip_reset = false;
    }
    timer_del(s->event);
    s->ctrl = 0x07000000;
    s->count = s->reason = 0;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void watchdog_core_reset(void *opaque, int n, int level)
{
    RP2350Watchdog *s = opaque;

    if (level) {
        s->reason = 0; /* Section12.9: either core warm reset clears REASON. */
    }
}

static void watchdog_init(Object *obj)
{
    RP2350Watchdog *s = RP2350_WATCHDOG(obj);

    /* Scratch words start zero and survive soft reset. */
    s->event = timer_new_ns(QEMU_CLOCK_VIRTUAL, watchdog_event, s);
    s->tick = qdev_init_clock_in(DEVICE(s), "tick", watchdog_clock, s,
                                ClockPreUpdate | ClockUpdate);
    qdev_init_gpio_in_named(DEVICE(s), watchdog_core_reset, "core-reset", 1);
    memory_region_init_io(&s->mmio, obj, &watchdog_ops, s,
                          TYPE_RP2350_WATCHDOG, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->reset);
}

static void watchdog_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = watchdog_reset;
}

static const TypeInfo watchdog_info = {
    .name = TYPE_RP2350_WATCHDOG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Watchdog),
    .instance_init = watchdog_init,
    .class_init = watchdog_class_init,
};

static void watchdog_register_types(void)
{
    type_register_static(&watchdog_info);
}

type_init(watchdog_register_types)
