/*
 * RP2350 USB DPRAM system-bus port and controller-disabled configuration.
 * No USB packet/controller, physical PHY or host/device operation is modeled.
 * Contract: datasheet release 8, section 12.7.1.1.3, tables 1309/1312/1329.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"

#define TYPE_RP2350_USBRAM "rp2350-usbram"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350USBRAM, RP2350_USBRAM)

struct RP2350USBRAM {
    SysBusDevice parent;
    MemoryRegion mmio;
    MemoryRegion ctrl;
    bool held_reset;
    uint32_t main_ctrl;
    uint32_t sie_ctrl;
    uint8_t bytes[4096];
};

static MemTxResult usbram_read(void *opaque, hwaddr offset, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350USBRAM *s = opaque;
    unsigned i;

    if (s->held_reset || attrs.fetch) {
        return MEMTX_ACCESS_ERROR;
    }
    *data = 0;
    for (i = 0; i < size; i++) {
        *data |= (uint64_t)s->bytes[offset + i] << (i * 8);
    }
    return MEMTX_OK;
}

static MemTxResult usbram_write(void *opaque, hwaddr offset, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350USBRAM *s = opaque;
    unsigned i;

    if (s->held_reset || attrs.fetch) {
        return MEMTX_ACCESS_ERROR;
    }
    for (i = 0; i < size; i++) {
        s->bytes[offset + i] = data >> (i * 8);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps usbram_ops = {
    .read_with_attrs = usbram_read,
    .write_with_attrs = usbram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static MemTxResult usbctrl_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350USBRAM *s = opaque;

    if (attrs.fetch) {
        return MEMTX_DECODE_ERROR;
    }
    switch (offset & 0xfff) {
    case 0x40:
        *data = s->main_ctrl;
        break;
    case 0x4c:
        *data = s->sie_ctrl;
        break;
    case 0x90:
        *data = 0; /* Interrupt enables stay disabled. */
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult usbctrl_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    RP2350USBRAM *s = opaque;
    unsigned reg = offset & 0xfff;
    uint32_t old, next;

    if (attrs.fetch || s->held_reset) {
        return MEMTX_ACCESS_ERROR;
    }
    if (reg == 0x90) {
        /* Table1329: accept only idempotent disabled INTE writes. */
        return offset < 0x3000 && (data & 0xffffff) ?
               MEMTX_DECODE_ERROR : MEMTX_OK;
    }
    if (reg == 0x40) {
        old = s->main_ctrl;
        data &= 0x80000007;
    } else if (reg == 0x4c) {
        old = s->sie_ctrl;
        data &= 0xff0fbf5f;
    } else {
        return MEMTX_ACCESS_ERROR;
    }
    next = offset < 0x1000 ? data : offset < 0x2000 ? old ^ data :
           offset < 0x3000 ? old | data : old & ~data;
    if (reg == 0x40) {
        /* Table1309: PHY_ISO storage, not a modeled physical PHY effect. */
        if (next & ~4u) {
            return MEMTX_DECODE_ERROR;
        }
        s->main_ctrl = next;
        return MEMTX_OK;
    }
    /* Only TRANSCEIVER_PD may change; controller operations remain unsupported. */
    if ((next & ~0x40000u) != 0x8000) {
        return MEMTX_DECODE_ERROR;
    }
    s->sie_ctrl = next;
    return MEMTX_OK;
}

static const MemoryRegionOps usbctrl_ops = {
    .read_with_attrs = usbctrl_read,
    .write_with_attrs = usbctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void usbram_reset_input(void *opaque, int n, int level)
{
    RP2350USBRAM *s = opaque;

    /* No SRAM clearing is specified: retained contents are not qualified. */
    s->held_reset = level;
    if (level) {
        s->main_ctrl = 4;
        s->sie_ctrl = 0x8000;
    }
}

static void usbram_init(Object *obj)
{
    RP2350USBRAM *s = RP2350_USBRAM(obj);

    s->main_ctrl = 4;
    qdev_init_gpio_in_named(DEVICE(s), usbram_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &usbram_ops, s,
                          TYPE_RP2350_USBRAM, sizeof(s->bytes));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    memory_region_init_io(&s->ctrl, obj, &usbctrl_ops, s,
                          "rp2350-usb-power", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->ctrl);
}

static const TypeInfo usbram_info = {
    .name = TYPE_RP2350_USBRAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350USBRAM),
    .instance_init = usbram_init,
};

static void usbram_register_types(void)
{
    type_register_static(&usbram_info);
}

type_init(usbram_register_types)
