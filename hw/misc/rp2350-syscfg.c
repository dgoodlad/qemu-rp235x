/*
 * RP2350 SYSCFG control surface. Downstream analog, debug, synchronizer and
 * memory-power effects are not modeled; see docs/specs/rp2350-syscfg.rst.
 * Contract: datasheet release 8, section 12.15.2, tables 1429-1435.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"

#define TYPE_RP2350_SYSCFG "rp2350-syscfg"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Syscfg, RP2350_SYSCFG)

struct RP2350Syscfg {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *clk;
    uint32_t regs[6];
    bool held;
};

static const uint32_t writable[] = {
    0, 0xffffffff, 0xff00ffff, 0xe, 0x1fff, 0xff,
};

static MemTxResult syscfg_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350Syscfg *s = opaque;
    unsigned reg = (offset & 0xfff) / 4;

    if (s->held || !clock_get(s->clk) || reg >= ARRAY_SIZE(s->regs)) {
        return MEMTX_DECODE_ERROR;
    }
    *data = s->regs[reg] >> ((offset & 3) * 8);
    return MEMTX_OK;
}

static MemTxResult syscfg_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    RP2350Syscfg *s = opaque;
    unsigned reg = (offset & 0xfff) / 4;

    if (s->held || !clock_get(s->clk) || reg >= ARRAY_SIZE(s->regs)) {
        return MEMTX_DECODE_ERROR;
    }
    /* APB narrow writes replicate their byte/halfword across all lanes. */
    if (size == 1) {
        data = (data & 0xff) * 0x01010101u;
    } else if (size == 2) {
        data = (data & 0xffff) * 0x00010001u;
    }
    data &= writable[reg];
    switch (offset >> 12) {
    case 0:
        s->regs[reg] = data;
        break;
    case 1:
        s->regs[reg] ^= data;
        break;
    case 2:
        s->regs[reg] |= data;
        break;
    case 3:
        s->regs[reg] &= ~data;
        break;
    default:
        g_assert_not_reached();
    }
    return MEMTX_OK;
}

static const MemoryRegionOps syscfg_ops = {
    .read_with_attrs = syscfg_read,
    .write_with_attrs = syscfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void syscfg_reset(Object *obj, ResetType type)
{
    RP2350Syscfg *s = RP2350_SYSCFG(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[3] = 6; /* SWDO undefined in silicon; deterministic zero fixture. */
}

static void syscfg_reset_input(void *opaque, int n, int level)
{
    RP2350Syscfg *s = opaque;

    if (level && !s->held) {
        syscfg_reset(OBJECT(s), RESET_TYPE_COLD);
    }
    s->held = level;
}

static void syscfg_init(Object *obj)
{
    RP2350Syscfg *s = RP2350_SYSCFG(obj);

    s->held = true;
    syscfg_reset(obj, RESET_TYPE_COLD);
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", NULL, NULL, 0);
    qdev_init_gpio_in_named(DEVICE(s), syscfg_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &syscfg_ops, s,
                          TYPE_RP2350_SYSCFG, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void syscfg_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = syscfg_reset;
}

static const TypeInfo syscfg_info = {
    .name = TYPE_RP2350_SYSCFG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Syscfg),
    .instance_init = syscfg_init,
    .class_init = syscfg_class_init,
};

static void syscfg_register_types(void)
{
    type_register_static(&syscfg_info);
}

type_init(syscfg_register_types)
