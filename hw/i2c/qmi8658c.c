/*
 * QMI8658C startup/register-only profile. No sensor/FIFO engine.
 * Derivation and ambiguous auto-increment convention:
 * tests/qtest/rp2350-i2c-devices/derivation.md
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "qemu/module.h"
#include "migration/vmstate.h"

#define TYPE_QMI8658C "qmi8658c"
OBJECT_DECLARE_SIMPLE_TYPE(QMI8658CState, QMI8658C)

struct QMI8658CState {
    I2CSlave parent_obj;
    uint8_t ctrl1;
    uint8_t ctrl2;
    uint8_t ctrl3;
    uint8_t ctrl7;
    uint8_t pointer;
    bool need_pointer;
    bool pointer_ai;
};

static void qmi8658c_reset(DeviceState *dev)
{
    QMI8658CState *s = QMI8658C(dev);

    s->ctrl1 = 0x20;
    s->ctrl2 = s->ctrl3 = s->ctrl7 = 0;
    s->pointer = 0;
    s->need_pointer = true;
    s->pointer_ai = false;
}

static bool qmi8658c_supported(uint8_t reg)
{
    return reg == 0 || reg == 2 || reg == 3 || reg == 4 ||
        reg == 8 || reg == 0x60;
}

static void qmi8658c_advance(QMI8658CState *s)
{
    /* OR is a profile convention, not a resolved silicon precedence rule. */
    if (s->pointer_ai || (s->ctrl1 & 0x40)) {
        s->pointer = (s->pointer + 1) & 0x7f;
    }
}

static int qmi8658c_send(I2CSlave *i2c, uint8_t data)
{
    QMI8658CState *s = QMI8658C(i2c);

    if (s->need_pointer) {
        if (!qmi8658c_supported(data & 0x7f)) {
            return -1;
        }
        s->pointer = data & 0x7f;
        s->pointer_ai = data & 0x80;
        s->need_pointer = false;
        return 0;
    }
    switch (s->pointer) {
    case 2:
        s->ctrl1 = data & 0xe1;
        break;
    case 3:
        s->ctrl2 = data;
        break;
    case 4:
        s->ctrl3 = data;
        break;
    case 8:
        s->ctrl7 = data & 0xdb;
        break;
    case 0x60:
        if (data == 0xb0) {
            qmi8658c_reset(DEVICE(s));
            return 0;
        }
        break;
    default:
        return -1;
    }
    qmi8658c_advance(s);
    return 0;
}

static uint8_t qmi8658c_recv(I2CSlave *i2c)
{
    QMI8658CState *s = QMI8658C(i2c);
    uint8_t value;

    switch (s->pointer) {
    case 0:
        value = 5;
        break;
    case 2:
        value = s->ctrl1;
        break;
    case 3:
        value = s->ctrl2;
        break;
    case 4:
        value = s->ctrl3;
        break;
    case 8:
        value = s->ctrl7;
        break;
    default:
        value = 0xff;
        break;
    }
    qmi8658c_advance(s);
    return value;
}

static int qmi8658c_event(I2CSlave *i2c, enum i2c_event event)
{
    QMI8658CState *s = QMI8658C(i2c);

    if (event == I2C_START_SEND) {
        s->need_pointer = true;
    }
    return event == I2C_START_SEND_ASYNC ? -1 : 0;
}

static void qmi8658c_realize(DeviceState *dev, Error **errp)
{
    qmi8658c_reset(dev);
}

static const VMStateDescription qmi8658c_vmstate = {
    .name = TYPE_QMI8658C,
    .unmigratable = 1,
};

static void qmi8658c_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = qmi8658c_event;
    sc->send = qmi8658c_send;
    sc->recv = qmi8658c_recv;
    dc->realize = qmi8658c_realize;
    device_class_set_legacy_reset(dc, qmi8658c_reset);
    dc->vmsd = &qmi8658c_vmstate;
    dc->desc = "QMI8658C bounded startup/register profile";
}

static const TypeInfo qmi8658c_info = {
    .name = TYPE_QMI8658C,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(QMI8658CState),
    .class_init = qmi8658c_class_init,
};

static void qmi8658c_register_types(void)
{
    type_register_static(&qmi8658c_info);
}
type_init(qmi8658c_register_types)
