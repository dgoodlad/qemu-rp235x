/*
 * RP2350 read-only XIP cache subset, datasheet release8 section4.4.1.
 * Real line allocation/lookup/invalidation, not a cached-window RAM alias.
 * Read-only external memory and pinned cache SRAM; no dirty/writeback.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/irq.h"
#include "hw/misc/rp2350-clock-phase.h"
#include "hw/misc/rp2350-xip-image.h"
#include "migration/vmstate.h"

#define TYPE_RP2350_XIP "rp2350-xip"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350XIP, RP2350_XIP)

struct RP2350XIP {
    SysBusDevice parent;
    MemoryRegion mmio, memory, aux, *downstream;
    AddressSpace bus;
    Clock *clk;
    QEMUTimer *stream_event;
    uint32_t stream_addr, stream_count, fifo[2];
    unsigned fifo_count;
    MemTxAttrs stream_attrs;
    RP2350ClockPhase stream_phase, cooldown_phase;
    struct {
        uint32_t tag;
        bool valid, pinned;
        uint8_t bytes[8];
    } line[1024][2];
    uint32_t ctrl, hits, accesses;
    qemu_irq image_changed;
};

/* A pinned lower-half line can hold bytes that differ from the flash image. */
#define XIP_LINE_BLOCKS_IMAGE(line) ((line).pinned && (line).tag < 0x2000000)

bool rp2350_xip_image_allowed(DeviceState *dev, bool secure)
{
    RP2350XIP *s = RP2350_XIP(dev);

    if (!(s->ctrl & (secure ? 1 : 2)) || !clock_is_enabled(s->clk)) {
        return false;
    }
    /* Pinning can retain bytes unlike the flash image. Keep that case live.
     * Upper-half pinned SRAM never overlaps an image and remains checked.
     */
    for (unsigned set = 0; set < 1024; set++) {
        for (unsigned way = 0; way < 2; way++) {
            if (XIP_LINE_BLOCKS_IMAGE(s->line[set][way])) {
                return false;
            }
        }
    }
    return true;
}

static void xip_stream_schedule(RP2350XIP *s)
{
    rp2350_phase_sync(&s->cooldown_phase, s->clk);
    if (s->stream_count && s->fifo_count < 2 && clock_get(s->clk) &&
        !timer_pending(s->stream_event)) {
        /* One delayed functional read, not QSPI latency/bandwidth modeling. */
        if (!s->stream_phase.remaining) {
            rp2350_phase_start(&s->stream_phase, 1);
        }
        s->stream_phase.remaining = MAX(s->stream_phase.remaining,
                                        s->cooldown_phase.remaining);
        rp2350_phase_schedule(&s->stream_phase, s->stream_event, s->clk);
    }
}

static void xip_stream_complete(void *opaque)
{
    RP2350XIP *s = opaque;
    MemTxResult result;
    uint32_t word;

    s->stream_phase.remaining = 0;
    word = address_space_ldl_le(&s->bus,
        (s->stream_addr & 0x3ffffff) | 0x4000000, s->stream_attrs, &result);

    if (result != MEMTX_OK) {
        /* No invented error/status bit or successful zero word on a failed
         * backend access. This unsupported stream stays incomplete. */
        return;
    }
    s->fifo[s->fifo_count++] = word;
    s->stream_addr += 4;
    s->stream_count--;
    xip_stream_schedule(s);
}

static void xip_stream_clock(void *opaque, ClockEvent event)
{
    RP2350XIP *s = opaque;

    if (event == ClockPreUpdate) {
        bool pending = s->stream_phase.remaining != 0;

        rp2350_phase_sync(&s->cooldown_phase, s->clk);
        rp2350_phase_sync(&s->stream_phase, s->clk);
        if (pending && !s->stream_phase.remaining) {
            timer_del(s->stream_event);
            xip_stream_complete(s);
        }
        timer_del(s->stream_event);
    } else {
        xip_stream_schedule(s);
    }
}

static MemTxResult xip_stream_pop(RP2350XIP *s, uint64_t *data)
{
    if (!s->fifo_count) {
        return MEMTX_DECODE_ERROR; /* Empty-read behavior not qualified. */
    }
    *data = s->fifo[0];
    s->fifo[0] = s->fifo[1];
    s->fifo_count--;
    xip_stream_schedule(s);
    return MEMTX_OK;
}

static MemTxResult xip_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350XIP *s = opaque;
    unsigned window = offset >> 26;
    unsigned set = (offset >> 3) & 1023;
    bool secure = attrs.secure || attrs.unspecified;
    unsigned first = (s->ctrl & 0x200) && !secure ? 1 : 0;
    unsigned end = s->ctrl & 0x200 ? first + 1 : 2;
    unsigned way, i;
    uint8_t bytes[8], victim;
    MemTxResult result;
    uint32_t tag = offset & 0x3fffff8;

    if (window == 2) {
        return MEMTX_DECODE_ERROR; /* Write-only maintenance mirror. */
    }
    if ((window == 1 && (s->ctrl & (secure ? 0x10 : 0x20))) ||
        (window == 3 && (s->ctrl & (secure ? 0x40 : 0x80)))) {
        return MEMTX_ACCESS_ERROR;
    }
    if (s->accesses != UINT32_MAX) {
        s->accesses++;
    }
    if (window != 0 || !(s->ctrl & (secure ? 1 : 2))) {
        result = address_space_read(&s->bus,
                                     window ? offset : offset | 0x4000000,
                                     attrs, bytes, size);
    } else {
        for (way = first; way < end; way++) {
            if (s->line[set][way].valid && s->line[set][way].tag == tag) {
                if (s->hits != UINT32_MAX) {
                    s->hits++;
                }
                memcpy(bytes, s->line[set][way].bytes + (offset & 7), size);
                goto success;
            }
        }
        /* §4.4.3: every cache miss, including pinned-victim bypass, defers
         * background reads by nine clk_sys cycles. No physical arbitration
         * or serial timing claim is made here. */
        rp2350_phase_start(&s->cooldown_phase, 9);
        timer_del(s->stream_event);
        s->stream_phase.remaining = 0;
        xip_stream_schedule(s);
        for (way = first; way < end && s->line[set][way].valid; way++) {
        }
        if (way == end) {
            /* Random replacement, not physical RNG/timing equivalence. */
            qemu_guest_getrandom_nofail(&victim, sizeof(victim));
            way = s->ctrl & 0x200 ? first : victim & 1;
        }
        if (s->line[set][way].pinned) {
            /* One eviction attempt only (§4.4.1.3), then uncached access. */
            result = address_space_read(&s->bus, offset | 0x4000000,
                                         attrs, bytes, size);
            if (result != MEMTX_OK) {
                return result;
            }
            goto success;
        }
        /* Cache tags precede QMI translation. Publish only successful fills. */
        result = address_space_read(&s->bus, tag | 0x4000000,
                                     attrs, bytes, sizeof(bytes));
        if (result != MEMTX_OK) {
            return result;
        }
        memcpy(s->line[set][way].bytes, bytes, sizeof(bytes));
        s->line[set][way].tag = tag;
        s->line[set][way].valid = true;
        memmove(bytes, bytes + (offset & 7), size);
    }
    if (result != MEMTX_OK) {
        return result;
    }
success:
    *data = 0;
    for (i = 0; i < size; i++) {
        *data |= (uint64_t)bytes[i] << (8 * i);
    }
    return MEMTX_OK;
}

static MemTxResult xip_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350XIP *s = opaque;
    unsigned set = (offset >> 3) & 1023;
    unsigned op = offset & 7;
    bool secure = attrs.secure || attrs.unspecified;
    unsigned first = (s->ctrl & 0x200) && !secure ? 1 : 0;
    unsigned end = s->ctrl & 0x200 ? first + 1 : 2;
    bool pin_changed = false;

    if (attrs.fetch) {
        return MEMTX_DECODE_ERROR;
    }
    if ((offset >> 26) == 0 && offset >= 0x2000000 &&
        (s->ctrl & (secure ? 1 : 2))) {
        /* Upper half has no external QMI device. Only explicitly pinned
         * lines are writable SRAM; lower read-only flash remains Table450.
         */
        for (unsigned way = first; way < end; way++) {
            if (s->line[set][way].pinned &&
                s->line[set][way].tag == (offset & 0x3fffff8)) {
                if (s->accesses != UINT32_MAX) {
                    s->accesses++;
                }
                if (s->hits != UINT32_MAX) {
                    s->hits++;
                }
                for (unsigned i = 0; i < size; i++) {
                    s->line[set][way].bytes[(offset & 7) + i] = data >> (8 * i);
                }
                return MEMTX_OK;
            }
        }
    }
    if ((offset >> 26) != 2) {
        /* Table450: default read-only stores are reads, including allocation
         * and the original transaction's permissions/errors. No flash write.
         */
        return xip_read(opaque, offset, &data, size, attrs);
    }
    if (!secure && !(s->ctrl & 0x100)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (s->ctrl & 8) {
        return MEMTX_DECODE_ERROR; /* Powered-down tag operations unsupported. */
    }
    if (op == 0 || op == 1) {
        unsigned way = s->ctrl & 0x200 ? first : (offset >> 13) & 1;

        if (op == 0) {
            pin_changed = XIP_LINE_BLOCKS_IMAGE(s->line[set][way]);
            s->line[set][way].valid = false;
            s->line[set][way].pinned = false;
        } /* Clean is a no-op: no dirty lines in the read-only subset. */
    } else if (op == 2 || op == 3) {
        for (unsigned way = first; way < end; way++) {
            if (op == 2 &&
                s->line[set][way].tag == (offset & 0x3fffff8)) {
                pin_changed |= XIP_LINE_BLOCKS_IMAGE(s->line[set][way]);
                s->line[set][way].valid = false;
                s->line[set][way].pinned = false;
            }
        }
    } else if (op == 7) {
        unsigned way = s->ctrl & 0x200 ? first : (offset >> 13) & 1;
        uint32_t tag = offset & 0x3fffff8;

        /* Pin first invalidates any eligible duplicate, then replaces the
         * selected tag/state without fetching or modifying data memory.
         */
        for (unsigned i = first; i < end; i++) {
            if (s->line[set][i].tag == tag) {
                s->line[set][i].valid = s->line[set][i].pinned = false;
            }
        }
        pin_changed |= XIP_LINE_BLOCKS_IMAGE(s->line[set][way]);
        s->line[set][way].tag = tag;
        s->line[set][way].valid = s->line[set][way].pinned = true;
        pin_changed |= XIP_LINE_BLOCKS_IMAGE(s->line[set][way]);
    } else {
        return MEMTX_DECODE_ERROR; /* Reserved maintenance operation. */
    }
    /*
     * Published images depend on the cache only through pinned lines
     * (rp2350_xip_image_allowed). Dropping an unpinned line changes neither
     * the image bytes nor whether they may be published.
     */
    if (pin_changed) {
        qemu_irq_pulse(s->image_changed);
    }
    return MEMTX_OK;
}

static MemTxResult xip_reg_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350XIP *s = opaque;

    switch (offset & 0xfff) {
    case 0:
        *data = s->ctrl;
        break;
    case 8:
        *data = (s->fifo_count == 2 ? 4 : 0) | (!s->fifo_count ? 2 : 0);
        break;
    case 0xc:
        *data = s->hits;
        break;
    case 0x10:
        *data = s->accesses;
        break;
    case 0x14:
        *data = s->stream_addr;
        break;
    case 0x18:
        *data = s->stream_count;
        break;
    case 0x1c:
        return xip_stream_pop(s, data);
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult xip_reg_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    RP2350XIP *s = opaque;
    uint32_t next;

    switch (offset & 0xfff) {
    case 0:
        if (!attrs.secure && !attrs.unspecified) {
            return MEMTX_OK; /* Table449: CTRL is read-only to NS. */
        }
        data &= 0xffb;
        next = offset < 0x1000 ? data : offset < 0x2000 ? s->ctrl ^ data :
               offset < 0x3000 ? s->ctrl | data : s->ctrl & ~data;
        if (next & 0xc00) {
            return MEMTX_DECODE_ERROR; /* No writable external memory. */
        }
        s->ctrl = next & 8 ? next & ~3 : next;
        qemu_irq_pulse(s->image_changed);
        break;
    case 0xc:
        s->hits = 0;
        break;
    case 0x10:
        s->accesses = 0;
        break;
    case 0x14:
        if (s->stream_count) {
            return MEMTX_DECODE_ERROR; /* Active redirection unqualified. */
        }
        next = offset < 0x1000 ? data : offset < 0x2000 ? s->stream_addr ^ data :
               offset < 0x3000 ? s->stream_addr | data : s->stream_addr & ~data;
        s->stream_addr = next & ~3u;
        break;
    case 0x18:
        if (offset != 0x18 || (s->stream_count && (data & 0x3fffff))) {
            return MEMTX_DECODE_ERROR; /* Atomic/restart action unqualified. */
        }
        timer_del(s->stream_event);
        s->stream_phase.remaining = 0;
        s->stream_count = data & 0x3fffff;
        s->stream_attrs = attrs;
        xip_stream_schedule(s);
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps xip_ops = {
    .read_with_attrs = xip_read,
    .write_with_attrs = xip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps xip_reg_ops = {
    .read_with_attrs = xip_reg_read,
    .write_with_attrs = xip_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static MemTxResult xip_aux_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    return offset ? MEMTX_DECODE_ERROR : xip_stream_pop(opaque, data);
}

static MemTxResult xip_aux_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps xip_aux_ops = {
    .read_with_attrs = xip_aux_read,
    .write_with_attrs = xip_aux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void xip_reset(Object *obj, ResetType type)
{
    RP2350XIP *s = RP2350_XIP(obj);

    /* Cache data/tags retain across reset; initial-invalid is a fixture
     * convention, not silicon's unspecified power-on cache contents. */
    s->ctrl = 0x83;
    s->hits = s->accesses = 0;
    timer_del(s->stream_event);
    s->stream_addr = s->stream_count = s->fifo_count = 0;
    s->stream_phase.remaining = s->cooldown_phase.remaining = 0;
    qemu_irq_pulse(s->image_changed);
}

static void xip_realize(DeviceState *dev, Error **errp)
{
    RP2350XIP *s = RP2350_XIP(dev);

    if (!s->downstream) {
        error_setg(errp, "rp2350-xip requires downstream QMI");
        return;
    }
    address_space_init(&s->bus, s->downstream, TYPE_RP2350_XIP);
}

static void xip_init(Object *obj)
{
    RP2350XIP *s = RP2350_XIP(obj);

    s->stream_event = timer_new_ns(QEMU_CLOCK_VIRTUAL, xip_stream_complete, s);
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", xip_stream_clock, s,
                               ClockPreUpdate | ClockUpdate);
    qdev_init_gpio_out_named(DEVICE(s), &s->image_changed, "image-changed", 1);
    memory_region_init_io(&s->memory, obj, &xip_ops, s, TYPE_RP2350_XIP,
                          0x10000000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->memory);
    memory_region_init_io(&s->mmio, obj, &xip_reg_ops, s, "rp2350-xip-ctrl",
                          0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    memory_region_init_io(&s->aux, obj, &xip_aux_ops, s, "rp2350-xip-stream", 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->aux);
}

static void xip_finalize(Object *obj)
{
    timer_free(RP2350_XIP(obj)->stream_event);
}

static const Property xip_properties[] = {
    DEFINE_PROP_LINK("downstream", RP2350XIP, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static const VMStateDescription xip_vmstate = {
    .name = TYPE_RP2350_XIP,
    .unmigratable = 1,
};

static void xip_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = xip_realize;
    dc->vmsd = &xip_vmstate;
    device_class_set_props(dc, xip_properties);
    RESETTABLE_CLASS(oc)->phases.hold = xip_reset;
}

static const TypeInfo xip_info = {
    .name = TYPE_RP2350_XIP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350XIP),
    .instance_init = xip_init,
    .instance_finalize = xip_finalize,
    .class_init = xip_class_init,
};

static void xip_register_types(void)
{
    type_register_static(&xip_info);
}

type_init(xip_register_types)
