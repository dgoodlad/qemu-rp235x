/*
 * RP2350 SYSINFO identity subset for the selected stepping.
 * Datasheet C.1 and Tables 1425-1428; A2 values were read from silicon, see
 * docs/specs/rp2350-measurements.rst. PLATFORM and held-reset behavior are
 * model conventions.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"

#define TYPE_RP2350_SYSINFO "rp2350-sysinfo"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Sysinfo, RP2350_SYSINFO)

struct RP2350Sysinfo {
    SysBusDevice parent;
    MemoryRegion mmio;
    bool held_reset;
    bool a2_target_identity;
    bool package_qfn80;
};

static MemTxResult sysinfo_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350Sysinfo *s = opaque;

    if (!s->held_reset) {
        switch (offset & 0xfff) {
        case 0:
            *data = s->a2_target_identity ? 0x20004927 : 0x30004927;
            return MEMTX_OK;
        case 4:
            /* Board package profile (0 = QFN-80), not physical identification. */
            *data = !s->package_qfn80;
            return MEMTX_OK;
        case 8:
            *data = 2; /* ASIC convention; observed A2 PLATFORM0 unresolved. */
            return MEMTX_OK;
        case 0x14:
            if (s->a2_target_identity) {
                /* Live named-target observation, not a guessed A4 hash. */
                *data = 0x5a09d5a2;
                return MEMTX_OK;
            }
            break;
        }
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-sysinfo: unsupported read at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static MemTxResult sysinfo_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    qemu_log_mask(LOG_UNIMP, "rp2350-sysinfo: unsupported write at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps sysinfo_ops = {
    .read_with_attrs = sysinfo_read,
    .write_with_attrs = sysinfo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sysinfo_reset_input(void *opaque, int n, int level)
{
    RP2350Sysinfo *s = opaque;

    s->held_reset = level;
}

static void sysinfo_init(Object *obj)
{
    RP2350Sysinfo *s = RP2350_SYSINFO(obj);

    s->held_reset = true;
    qdev_init_gpio_in_named(DEVICE(s), sysinfo_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &sysinfo_ops, s,
                          TYPE_RP2350_SYSINFO, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property sysinfo_props[] = {
    DEFINE_PROP_BOOL("a2-target-identity", RP2350Sysinfo,
                     a2_target_identity, false),
    DEFINE_PROP_BOOL("package-qfn80", RP2350Sysinfo, package_qfn80, false),
};

static void sysinfo_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_props(DEVICE_CLASS(oc), sysinfo_props);
}

static const TypeInfo sysinfo_info = {
    .name = TYPE_RP2350_SYSINFO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Sysinfo),
    .instance_init = sysinfo_init,
    .class_init = sysinfo_class_init,
};

static void sysinfo_register_types(void)
{
    type_register_static(&sysinfo_info);
}

type_init(sysinfo_register_types)
