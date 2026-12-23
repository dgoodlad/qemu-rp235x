/*
 * RP2350 Secure boot RAM and boot locks.
 * Contracts: RP2350 datasheet release 8, sections 2.1.3 and 4.3.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"

#define TYPE_RP2350_BOOTRAM "rp2350-bootram"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350BootRAM, RP2350_BOOTRAM)

struct RP2350BootRAM {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint32_t ram[256], write_once[2];
    uint8_t locks;
};

static MemTxResult bootram_read(void *opaque, hwaddr offset, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350BootRAM *s = opaque;

    if (attrs.fetch || (!attrs.secure && !attrs.unspecified)) {
        return MEMTX_ACCESS_ERROR;
    }
    offset &= 0xfff;
    if (offset < 0x400) {
        *data = s->ram[offset / 4] >> (8 * (offset & 3));
        return MEMTX_OK;
    }
    if (size != 4) {
        return MEMTX_DECODE_ERROR;
    }
    if (offset == 0x800 || offset == 0x804) {
        *data = s->write_once[(offset - 0x800) / 4];
    } else if (offset == 0x808) {
        *data = s->locks;
    } else if (offset >= 0x80c && offset <= 0x828) {
        unsigned mask = 1u << ((offset - 0x80c) / 4);

        *data = s->locks & mask;
        s->locks &= ~mask;
    } else {
        qemu_log_mask(LOG_UNIMP, "rp2350-bootram: read at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult bootram_write(void *opaque, hwaddr offset, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350BootRAM *s = opaque;
    unsigned alias = (offset >> 12) & 3;
    uint32_t *word;
    uint32_t mask = UINT32_MAX >> (32 - size * 8);

    if (attrs.fetch || (!attrs.secure && !attrs.unspecified)) {
        return MEMTX_ACCESS_ERROR;
    }
    offset &= 0xfff;
    if (offset < 0x400) {
        word = &s->ram[offset / 4];
        mask <<= 8 * (offset & 3);
        data <<= 8 * (offset & 3);
    } else if (size != 4) {
        return MEMTX_DECODE_ERROR;
    } else if (offset == 0x800 || offset == 0x804) {
        /* Atomic aliases cannot clear write-once bits either. */
        if (alias != 3) {
            s->write_once[(offset - 0x800) / 4] |= data;
        }
        return MEMTX_OK;
    } else if (offset >= 0x80c && offset <= 0x828) {
        s->locks |= 1u << ((offset - 0x80c) / 4);
        return MEMTX_OK;
    } else if (offset == 0x808) {
        if (alias) {
            return MEMTX_DECODE_ERROR;
        }
        s->locks = data & 0xff;
        return MEMTX_OK;
    } else {
        qemu_log_mask(LOG_UNIMP, "rp2350-bootram: write at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    switch (alias) {
    case 0:
        *word = (*word & ~mask) | data;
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

static const MemoryRegionOps bootram_ops = {
    .read_with_attrs = bootram_read,
    .write_with_attrs = bootram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void bootram_reset(Object *obj, ResetType type)
{
    RP2350BootRAM *s = RP2350_BOOTRAM(obj);

    memset(s->write_once, 0, sizeof(s->write_once));
    s->locks = 0xff;
    /* SRAM contents are not reset by the peripheral register reset. */
}

static void bootram_init(Object *obj)
{
    RP2350BootRAM *s = RP2350_BOOTRAM(obj);

    memory_region_init_io(&s->mmio, obj, &bootram_ops, s, TYPE_RP2350_BOOTRAM,
                          0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void bootram_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = bootram_reset;
}

static const TypeInfo bootram_info = {
    .name = TYPE_RP2350_BOOTRAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350BootRAM),
    .instance_init = bootram_init,
    .class_init = bootram_class_init,
};

static void bootram_register_types(void)
{
    type_register_static(&bootram_info);
}

type_init(bootram_register_types)
