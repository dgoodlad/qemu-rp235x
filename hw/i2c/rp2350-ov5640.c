/*
 * Bounded OV5640 SCCB control profile for Waveshare RP2350 boards.
 * Not an ISP, frame source, electrical model, or physical module identity.
 * Authority and explicit conventions: tests/qtest/rp2350-camera/derivation.md
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/rp2350-ov5640.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/timer.h"

static const struct {
    uint16_t address;
    uint8_t value;
    bool known, readonly;
} defaults[] = {
#include "rp2350-ov5640-defaults.inc"
};

struct RP2350OV5640 {
    I2CSlave parent;
    uint8_t values[G_N_ELEMENTS(defaults)];
    bool known[G_N_ELEMENTS(defaults)];
    uint16_t pointer;
    unsigned address_bytes;
    bool pointer_valid, pwdn, xclk;
    int64_t clock_ready, reset_ready;
    NotifierList observers;
};

static int reg_index(uint16_t address)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(defaults); i++) {
        if (defaults[i].address == address) {
            return i;
        }
    }
    return -1;
}

static void sensor_reset(DeviceState *dev)
{
    RP2350OV5640 *s = RP2350_OV5640(dev);

    for (unsigned i = 0; i < G_N_ELEMENTS(defaults); i++) {
        s->values[i] = defaults[i].value;
        s->known[i] = defaults[i].known;
    }
    s->pointer_valid = false;
    s->address_bytes = 0;
    /* Bounded convention: software/global reset restores this whole map. */
    s->reset_ready = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000;
    notifier_list_notify(&s->observers, dev);
}

static void sensor_pwdn(void *opaque, int n, int level)
{
    RP2350OV5640 *s = opaque;

    if (s->pwdn != !!level) {
        s->pwdn = !!level; /* Retains registers, unlike reset. */
        notifier_list_notify(&s->observers, DEVICE(s));
    }
}

static void sensor_xclk(void *opaque, int n, int level)
{
    RP2350OV5640 *s = opaque;

    if (s->xclk == !!level) {
        return;
    }
    if (level) {
        s->clock_ready = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000;
    }
    s->xclk = !!level;
    notifier_list_notify(&s->observers, DEVICE(s));
}

static bool available(RP2350OV5640 *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* Explicit profile gates, not a datasheet ACK/NACK truth table. */
    return !s->pwdn && s->xclk && now >= s->clock_ready &&
           now >= s->reset_ready;
}

RP2350OV5640Snapshot rp2350_ov5640_snapshot(DeviceState *dev)
{
    RP2350OV5640 *s = RP2350_OV5640(dev);

    return (RP2350OV5640Snapshot) {
        .stream_enabled = !(s->values[reg_index(0x3008)] & 0xc0),
        .pwdn = s->pwdn,
        .xclk_valid = s->xclk,
        .ready = available(s),
        .width = (s->values[reg_index(0x3808)] << 8) |
                 s->values[reg_index(0x3809)],
        .height = (s->values[reg_index(0x380a)] << 8) |
                  s->values[reg_index(0x380b)],
        .format_control = s->values[reg_index(0x4300)],
        .isp_format = s->values[reg_index(0x501f)],
        .ready_at_ns = MAX(s->clock_ready, s->reset_ready),
    };
}

void rp2350_ov5640_add_notifier(DeviceState *dev, Notifier *notifier)
{
    notifier_list_add(&RP2350_OV5640(dev)->observers, notifier);
}

static int sensor_send(I2CSlave *slave, uint8_t value)
{
    RP2350OV5640 *s = RP2350_OV5640(slave);
    int i;

    if (!available(s)) {
        return -1;
    }
    if (s->address_bytes < 2) {
        s->pointer = s->address_bytes ? s->pointer | value : value << 8;
        s->address_bytes++;
        if (s->address_bytes == 2) {
            s->pointer_valid = reg_index(s->pointer) >= 0;
            return s->pointer_valid ? 0 : -1;
        }
        return 0;
    }
    i = reg_index(s->pointer);
    if (i < 0 || defaults[i].readonly) {
        return -1;
    }
    if (s->pointer == 0x3008 && (value & 0x80)) {
        sensor_reset(DEVICE(s));
        return 0;
    }
    s->values[i] = value;
    s->known[i] = true;
    s->pointer++;
    notifier_list_notify(&s->observers, DEVICE(s));
    return 0;
}

static uint8_t sensor_recv(I2CSlave *slave)
{
    RP2350OV5640 *s = RP2350_OV5640(slave);
    int i = reg_index(s->pointer++);

    /* I2C recv cannot NACK: uncovered continuation returns explicit fill FF. */
    return available(s) && i >= 0 && s->known[i] ? s->values[i] : 0xff;
}

static int sensor_event(I2CSlave *slave, enum i2c_event event)
{
    RP2350OV5640 *s = RP2350_OV5640(slave);

    if (event == I2C_START_SEND) {
        s->address_bytes = 0;
        s->pointer_valid = false;
        return available(s) ? 0 : -1;
    }
    if (event == I2C_START_RECV) {
        int i = reg_index(s->pointer);

        return available(s) && s->pointer_valid && i >= 0 && s->known[i] ?
               0 : -1;
    }
    return event == I2C_START_SEND_ASYNC ? -1 : 0;
}

static void sensor_init(Object *obj)
{
    notifier_list_init(&RP2350_OV5640(obj)->observers);
    qdev_init_gpio_in_named(DEVICE(obj), sensor_pwdn, "pwdn", 1);
    qdev_init_gpio_in_named(DEVICE(obj), sensor_xclk, "xclk-valid", 1);
}

static void sensor_realize(DeviceState *dev, Error **errp)
{
    sensor_reset(dev);
}

static const VMStateDescription sensor_vmstate = {
    .name = TYPE_RP2350_OV5640,
    .unmigratable = 1,
};

static void sensor_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);

    sc->send = sensor_send;
    sc->recv = sensor_recv;
    sc->event = sensor_event;
    dc->realize = sensor_realize;
    dc->vmsd = &sensor_vmstate;
    dc->desc = "RP2350 bounded OV5640 SCCB control profile";
    device_class_set_legacy_reset(dc, sensor_reset);
}

static const TypeInfo sensor_info = {
    .name = TYPE_RP2350_OV5640,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(RP2350OV5640),
    .instance_init = sensor_init,
    .class_init = sensor_class_init,
};

static void sensor_register_types(void)
{
    type_register_static(&sensor_info);
}
type_init(sensor_register_types)
