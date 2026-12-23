/*
 * RP2350 pad digital control subset, not an electrical GPIO model.
 * Contracts: datasheet9.6/9.7; pinned pads_bank0.h / pads_qspi.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/core/resettable.h"
#include "hw/misc/rp2350-pads.h"
#include "hw/misc/rp2350-io.h"
#include "hw/ssi/rp2350-spi.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"

#define TYPE_RP2350_PADS "rp2350-pads"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Pads, RP2350_PADS)

struct RP2350Pads {
    SysBusDevice parent;
    MemoryRegion mmio;
    bool qspi, resolve_undriven, held_reset;
    uint16_t pad[48];
    bool oe[48], drive[48];
    bool value[48], ie[48];
    uint32_t from_io[48];
    uint64_t generation;
    RP2350PinSnapshot snapshot[48];
    DeviceState *io;
    ObjectPropertyAccessor *wire_set;
    bool refreshing[48];
    qemu_irq edge_demand[48];
    bool input[48], input_valid[48];
    uint8_t bias[48]; /* Bit0 down, bit1 up; isolated digital controls. */
    qemu_irq drive_enable[48], pull[96];
    qemu_irq state[48], input_to_io[48];
};

static void pads_refresh(RP2350Pads *s, unsigned n)
{
    if (s->io && !s->refreshing[n]) {
        s->refreshing[n] = true;
        rp2350_io_refresh_pin(s->io, n);
        s->refreshing[n] = false;
    }
}

static void pads_wire_set(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    RP2350Pads *s = RP2350_PADS(obj);

    if (s->io) {
        rp2350_io_invalidate(s->io);
    }
    s->wire_set(obj, v, name, opaque, errp);
}

void rp2350_pad_bind_io(DeviceState *pads, DeviceState *io)
{
    RP2350_PADS(pads)->io = io;
}

void rp2350_pad_set_edge_demand(DeviceState *pads, unsigned pin, bool needed)
{
    RP2350Pads *s = RP2350_PADS(pads);

    assert(pin < (s->qspi ? 6 : 48));
    pads_refresh(s, pin);
    qemu_set_irq(s->edge_demand[pin], needed);
}

static void pads_edge_demand(void *opaque, int n, int level)
{
    rp2350_pad_set_edge_demand(DEVICE(opaque), n, level);
}

static void pads_update(RP2350Pads *s, unsigned n)
{
    /* Section9.7: ISO freezes the existing signal, it does not force it low. */
    if (!(s->pad[n] & 0x100)) {
        s->drive[n] = s->oe[n] && !(s->pad[n] & 0x80);
        s->value[n] = !!(s->from_io[n] & (1u << 10));
        s->ie[n] = !!(s->pad[n] & 0x40);
        s->bias[n] = (s->pad[n] >> 2) & 3;
    }
    if (s->resolve_undriven && !s->input_valid[n]) {
        /* Without a pull or a driver the pin floats; it reads low here. */
        if (s->drive[n]) {
            s->input[n] = s->value[n];
        } else if (s->bias[n] != 3) {
            s->input[n] = s->bias[n] == 2;
        }
    }
    if (s->bias[n] == 3) {
        /* Bus keeper holds the pin's present level, never both resistors. */
        s->bias[n] = s->input[n] ? 2 : 1;
    }
    bool input = s->input[n] && s->ie[n];
    unsigned inover = (s->from_io[n] >> 25) & 3;
    bool post_input = inover < 2 ? input ^ inover : inover == 3;

    s->snapshot[n] = (RP2350PinSnapshot) {
        .state = s->value[n] | (s->drive[n] << 1) |
                 (s->input[n] << 2) | (s->input_valid[n] << 3) |
                 (input << 4) | (s->ie[n] << 5) |
                 ((s->pad[n] & 0x100) >> 2) | (s->pad[n] & 0x80) |
                 s->from_io[n] | (post_input << 27) |
                 ((s->input_valid[n] && s->ie[n]) << 28),
        .generation = ++s->generation,
        .virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
    };
    qemu_set_irq(s->state[n], s->snapshot[n].state);
    qemu_set_irq(s->input_to_io[n], input);
    qemu_set_irq(s->drive_enable[n], s->drive[n]);
    qemu_set_irq(s->pull[n], !!(s->bias[n] & 2));
    qemu_set_irq(s->pull[48 + n], !!(s->bias[n] & 1));
}

static MemTxResult pads_read(void *opaque, hwaddr offset, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350Pads *s = opaque;
    unsigned reg = (offset & 0xfff) / 4;

    if (!reg) {
        *data = 0; /* 3.3V fixture; voltage switching unsupported. */
    } else if (reg <= (s->qspi ? 6 : 48)) {
        *data = s->pad[reg - 1];
    } else {
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult pads_write(void *opaque, hwaddr offset, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350Pads *s = opaque;
    unsigned reg = (offset & 0xfff) / 4;
    uint32_t before, next, mask;

    if (reg > (s->qspi ? 6 : 48)) {
        return MEMTX_DECODE_ERROR;
    }
    if (reg) {
        pads_refresh(s, reg - 1);
    }
    mask = reg ? 0x1ff : 1;
    before = reg ? s->pad[reg - 1] : 0;
    switch (offset >> 12) {
    case 0:
        next = data & mask;
        break;
    case 1:
        next = before ^ (data & mask);
        break;
    case 2:
        next = before | (data & mask);
        break;
    default:
        next = before & ~(data & mask);
        break;
    }
    /* Bank0 electrical controls are stored, without electrical simulation.
     * Retain the QSPI/voltage subset and held-reset restrictions. */
    if ((next ^ before) & (s->held_reset ? UINT32_MAX :
                          ~(reg && !s->qspi ? 0x1ffu : 0x1ccu))) {
        return MEMTX_DECODE_ERROR;
    }
    if (reg && (next & 12) == 12 && !s->input_valid[reg - 1] &&
        !s->resolve_undriven) {
        /* No input sample means no defined bus-keeper control decision. */
        return MEMTX_DECODE_ERROR;
    }
    if (reg) {
        s->pad[reg - 1] = next;
        pads_update(s, reg - 1);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps pads_ops = {
    .read_with_attrs = pads_read,
    .write_with_attrs = pads_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void pads_reset_input(void *opaque, int n, int level)
{
    RP2350Pads *s = opaque;
    unsigned i;

    if (s->io) {
        rp2350_io_invalidate(s->io);
    }
    for (i = 0; i < (s->qspi ? 6 : 48); i++) {
        pads_refresh(s, i);
    }
    s->held_reset = level;
    if (level) {
        for (i = 0; i < (s->qspi ? 6 : 48); i++) {
            /* PADS peripheral reset does not reset the separate ISO control. */
            s->pad[i] = (s->pad[i] & 0x100) |
                        (s->qspi ? (i < 3 ? 0x56 : 0x5a) : 0x16);
        }
    }
    for (i = 0; i < (s->qspi ? 6 : 48); i++) {
        pads_update(s, i);
    }
}

static void pads_oe(void *opaque, int n, int level)
{
    RP2350Pads *s = opaque;

    pads_refresh(s, n);
    s->oe[n] = level;
    pads_update(s, n);
}

static void pads_input(void *opaque, int n, int level)
{
    RP2350Pads *s = opaque;

    if (s->io && !s->input_valid[n]) {
        rp2350_io_invalidate(s->io);
    }
    pads_refresh(s, n);
    s->input[n] = level;
    s->input_valid[n] = true;
    pads_update(s, n);
}

static void pads_io_state(void *opaque, int n, int level)
{
    RP2350Pads *s = opaque;

    s->from_io[n] = level;
    s->oe[n] = !!(level & (1u << 11));
    pads_update(s, n);
}

RP2350PinSnapshot rp2350_pad_snapshot(DeviceState *dev, unsigned pin)
{
    RP2350Pads *s = RP2350_PADS(dev);

    assert(pin < (s->qspi ? 6 : 48));
    pads_refresh(s, pin);
    return s->snapshot[pin];
}

/* The QSPI bank has the same properties, but only six pins. */
static bool pads_has_pin(RP2350Pads *s, unsigned pin, Error **errp)
{
    if (pin < (s->qspi ? 6 : 48)) {
        return true;
    }
    error_setg(errp, "this bank has no pin %u", pin);
    return false;
}

static void pads_get_state(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    RP2350Pads *s = RP2350_PADS(obj);
    unsigned pin = GPOINTER_TO_UINT(opaque);
    uint32_t value;

    if (!pads_has_pin(s, pin, errp)) {
        return;
    }
    value = rp2350_pad_snapshot(DEVICE(s), pin).state;
    visit_type_uint32(v, name, &value, errp);
}

static void pads_get_record(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    RP2350Pads *s = RP2350_PADS(obj);
    unsigned pin = GPOINTER_TO_UINT(opaque);
    uint64_t value;

    if (!pads_has_pin(s, pin, errp)) {
        return;
    }
    pads_refresh(s, pin);
    value = g_str_has_prefix(name, "pin-generation") ?
            s->snapshot[pin].generation : s->snapshot[pin].virtual_ns;
    visit_type_uint64(v, name, &value, errp);
}

static void pads_init(Object *obj)
{
    RP2350Pads *s = RP2350_PADS(obj);

    qdev_init_gpio_in_named(DEVICE(s), pads_reset_input, "reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), pads_oe, "oe-from-io", 48);
    qdev_init_gpio_in_named(DEVICE(s), pads_input, "input-fixture", 48);
    qdev_init_gpio_in_named(DEVICE(s), pads_io_state, "from-io-state", 48);
    qdev_init_gpio_in_named(DEVICE(s), pads_edge_demand, "edge-demand", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->edge_demand, "edge-demand-to-io", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->state, "digital-state", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->input_to_io, "input-to-io", 48);
    for (unsigned n = 0; n < 48; n++) {
        g_autofree char *name = g_strdup_printf("pin-state%u", n);
        g_autofree char *generation = g_strdup_printf("pin-generation%u", n);
        g_autofree char *time = g_strdup_printf("pin-time%u", n);

        object_property_add(obj, name, "uint32", pads_get_state, NULL,
                            NULL, GUINT_TO_POINTER(n));
        object_property_add(obj, generation, "uint64", pads_get_record, NULL,
                            NULL, GUINT_TO_POINTER(n));
        object_property_add(obj, time, "uint64", pads_get_record, NULL,
                            NULL, GUINT_TO_POINTER(n));
    }
    qdev_init_gpio_out_named(DEVICE(s), s->drive_enable, "drive-enable", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->pull, "pull", 96);
    static const char *const wires[] = {
        "digital-state", "drive-enable", "pull"
    };
    for (unsigned i = 0; i < ARRAY_SIZE(wires); i++) {
        s->wire_set = rp2350_spi_watch_gpio(DEVICE(s), wires[i],
                                           i == 2 ? 96 : 48, pads_wire_set);
    }
    memory_region_init_io(&s->mmio, obj, &pads_ops, s, TYPE_RP2350_PADS, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void pads_reset(Object *obj, ResetType type)
{
    RP2350Pads *s = RP2350_PADS(obj);

    if (s->io) {
        rp2350_io_invalidate(s->io);
    }
    /* Fixture global reset includes AON isolation-latch reset, unlike PADS. */
    for (unsigned n = 0; n < (s->qspi ? 6 : 48); n++) {
        s->pad[n] = s->qspi ? (n < 3 ? 0x156 : 0x15a) : 0x116;
        s->drive[n] = false;
        s->value[n] = false;
        s->ie[n] = s->qspi;
        s->bias[n] = (s->pad[n] >> 2) & 3;
        pads_update(s, n);
    }
}

static const Property pads_props[] = {
    DEFINE_PROP_BOOL("qspi", RP2350Pads, qspi, false),
    /* A pin with no external level takes it from its own driver or pull. */
    DEFINE_PROP_BOOL("resolve-undriven", RP2350Pads, resolve_undriven, false),
};

static void pads_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = pads_reset;
    device_class_set_props(DEVICE_CLASS(oc), pads_props);
}

static const TypeInfo pads_info = {
    .name = TYPE_RP2350_PADS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Pads),
    .instance_init = pads_init,
    .class_init = pads_class_init,
};

static void pads_register_types(void)
{
    type_register_static(&pads_info);
}

type_init(pads_register_types)
