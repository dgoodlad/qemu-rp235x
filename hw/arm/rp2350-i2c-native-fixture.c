/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test-only native CPU-view access and public raw touch injection. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/cst816d.h"
#include "hw/i2c/rp2350-ov5640.h"
#include "system/address-spaces.h"
#include "system/qtest.h"

#define TYPE_I2C_PROBE "rp2350-i2c-native-probe"
OBJECT_DECLARE_SIMPLE_TYPE(I2CProbe, I2C_PROBE)

struct I2CProbe {
    SysBusDevice parent;
    MemoryRegion mmio;
    AddressSpace *cpu[2];
    CST816DState *touch;
    DeviceState *camera;
    Notifier camera_changed;
    bool observing;
    RP2350OV5640Snapshot camera_last;
    uint32_t address, value, attrs, result;
};

static void camera_changed(Notifier *notifier, void *data)
{
    I2CProbe *s = container_of(notifier, I2CProbe, camera_changed);

    s->camera_last = rp2350_ov5640_snapshot(data);
}

static uint64_t probe_read(void *opaque, hwaddr addr, unsigned size)
{
    I2CProbe *s = opaque;

    if (addr >= 0x20) {
        RP2350OV5640Snapshot snapshot = addr < 0x30 || addr >= 0x40 ?
            rp2350_ov5640_snapshot(s->camera) : s->camera_last;

        switch (addr) {
        case 0x20:
        case 0x30:
            return snapshot.stream_enabled | (snapshot.pwdn << 1) |
                   (snapshot.xclk_valid << 2) | (snapshot.ready << 3);
        case 0x24:
        case 0x34:
            return snapshot.width | ((uint32_t)snapshot.height << 16);
        case 0x28:
        case 0x38:
            return snapshot.format_control | (snapshot.isp_format << 8);
        case 0x40: return (uint32_t)snapshot.ready_at_ns;
        case 0x44: return (uint64_t)snapshot.ready_at_ns >> 32;
        default: return 0;
        }
    }
    switch (addr) {
    case 0: return s->address;
    case 4: return s->value;
    case 8: return s->attrs;
    case 12: return s->result;
    default: return 0;
    }
}

static void probe_write(void *opaque, hwaddr addr, uint64_t value,
                         unsigned size)
{
    I2CProbe *s = opaque;

    switch (addr) {
    case 0:
        s->address = value;
        break;
    case 4:
        s->value = value;
        break;
    case 8:
        s->attrs = value;
        break;
    case 12: {
        MemTxAttrs attrs = { .secure = !!(s->attrs & 2),
                            .user = !!(s->attrs & 1),
                            .fetch = !!(s->attrs & 4) };
        uint8_t bytes[4];
        AddressSpace *as = s->cpu[!!(s->attrs & 8)];

        stl_le_p(bytes, s->value);
        if (value) {
            s->result = address_space_write(as, s->address, attrs, bytes, 4);
        } else {
            s->result = address_space_read(as, s->address, attrs, bytes, 4);
        }
        if (!value && s->result == MEMTX_OK) {
            s->value = ldl_le_p(bytes);
        }
        break;
    }
    case 16:
        s->result = cst816d_report(s->touch, value & 3, s->address & 0xfff,
                                  s->value & 0xfff, value >> 8);
        break;
    case 0x2c:
        if (!!value != s->observing) {
            if (value) {
                rp2350_ov5640_add_notifier(s->camera, &s->camera_changed);
                camera_changed(&s->camera_changed, s->camera);
            } else {
                notifier_remove(&s->camera_changed);
            }
            s->observing = !!value;
        }
        break;
    }
}

static const MemoryRegionOps probe_ops = {
    .read = probe_read,
    .write = probe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void probe_init(Object *obj)
{
    I2CProbe *s = I2C_PROBE(obj);

    s->camera_changed.notify = camera_changed;
    memory_region_init_io(&s->mmio, obj, &probe_ops, s, TYPE_I2C_PROBE, 0x48);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void probe_finalize(Object *obj)
{
    I2CProbe *s = I2C_PROBE(obj);

    if (s->observing) {
        notifier_remove(&s->camera_changed);
    }
    if (s->camera) {
        object_unref(s->camera);
    }
    for (unsigned i = 0; i < 2; i++) {
        if (s->cpu[i]) {
            address_space_destroy_free(s->cpu[i]);
        }
    }
}

static void (*native_init)(MachineState *machine);

static void fixture_init(MachineState *machine)
{
    if (!qtest_enabled()) {
        error_setg(&error_fatal, "I2C native fixture requires qtest");
        return;
    }
    native_init(machine);
    DeviceState *dev = qdev_new(TYPE_I2C_PROBE);
    I2CProbe *s = I2C_PROBE(dev);

    object_property_add_child(OBJECT(machine), "i2c-probe", OBJECT(dev));
    for (unsigned i = 0; i < 2; i++) {
        g_autofree char *path = g_strdup_printf("/machine/core%u", i);
        Object *core = object_resolve_path(path, NULL);
        MemoryRegion *view = MEMORY_REGION(object_property_get_link(core,
                                                   "memory", &error_fatal));

        s->cpu[i] = g_new0(AddressSpace, 1);
        address_space_init(s->cpu[i], view, "i2c-probe-native-cpu-view");
    }
    s->touch = CST816D(object_resolve_path("/machine/i2c-peers/touch", NULL));
    s->camera = DEVICE(object_resolve_path("/machine/camera-peers/sensor", NULL));
    object_ref(s->camera);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x70000000);
}

static void fixture_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    native_init = mc->init;
    mc->init = fixture_init;
    mc->desc = "Test-only native I2C CPU-view probe";
}

static const TypeInfo types[] = {
    { .name = TYPE_I2C_PROBE, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(I2CProbe), .instance_init = probe_init,
      .instance_finalize = probe_finalize },
    { .name = MACHINE_TYPE_NAME("rp2350-i2c-native-fixture"),
      .parent = MACHINE_TYPE_NAME("rp2350"),
      .class_init = fixture_class_init },
};
DEFINE_TYPES(types)
