/*
 * CST816D bounded board-firmware profile, not full chip emulation.
 * Source identities and exclusions:
 * tests/qtest/rp2350-i2c-devices/derivation.md
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/cst816d.h"
#include "hw/core/irq.h"
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "qapi/visitor.h"

struct CST816DState {
    I2CSlave parent_obj;
    qemu_irq irq;
    QEMUTimer *irq_timer;
    uint8_t report[6];
    uint8_t snapshot[6];
    uint8_t pointer;
    uint8_t irq_ctl;
    uint8_t dis_auto_sleep;
    bool need_pointer;
    bool reset_asserted;
    int64_t ready_ns;
    uint64_t report_reads;
};

static void cst816d_irq_release(void *opaque)
{
    CST816DState *s = opaque;
    qemu_set_irq(s->irq, 1);
}

static bool cst816d_ready(CST816DState *s)
{
    return !s->reset_asserted &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->ready_ns;
}

bool cst816d_report(CST816DState *s, unsigned event, unsigned x,
                    unsigned y, uint8_t gesture)
{
    bool changed, notify;

    if (event > 2 || x > 0xfff || y > 0xfff || !cst816d_ready(s)) {
        return false;
    }
    changed = (s->report[2] & 0x0f) != (x >> 8) ||
        s->report[3] != (x & 255) ||
        s->report[4] != (y >> 8) || s->report[5] != (y & 255);
    notify = (event != 2 && (s->irq_ctl & 0x40)) ||
        (event == 2 && changed && (s->irq_ctl & 0x20)) ||
        (gesture && (s->irq_ctl & 0x10));
    s->report[0] = gesture;
    s->report[1] = event == 1 ? 0 : 1;
    s->report[2] = (event << 6) | (x >> 8);
    s->report[3] = x;
    s->report[4] = y >> 8;
    s->report[5] = y;
    if (notify) {
        qemu_set_irq(s->irq, 0);
        timer_mod(s->irq_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
    return true;
}

static void cst816d_set_touch(Object *obj, const char *value, Error **errp)
{
    g_auto(GStrv) parts = g_strsplit(value, ":", -1);
    unsigned event, x, y;

    if (g_strv_length(parts) != 3) {
        goto invalid;
    }
    if (!strcmp(parts[0], "press")) {
        event = 0;
    } else if (!strcmp(parts[0], "release")) {
        event = 1;
    } else if (!strcmp(parts[0], "move")) {
        event = 2;
    } else {
        goto invalid;
    }
    if (!g_ascii_isdigit(parts[1][0]) || !g_ascii_isdigit(parts[2][0]) ||
        qemu_strtoui(parts[1], NULL, 10, &x) ||
        qemu_strtoui(parts[2], NULL, 10, &y) || x > 0xfff || y > 0xfff) {
        goto invalid;
    }
    if (!cst816d_report(CST816D(obj), event, x, y, 0)) {
        error_setg(errp, "CST816D is in reset or reset settling");
    }
    return;

invalid:
    error_setg(errp, "touch expects press:X:Y, move:X:Y or release:X:Y; "
               "X and Y must be decimal integers in 0..4095");
}

static void cst816d_get_report_reads(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    visit_type_uint64(v, name, &CST816D(obj)->report_reads, errp);
}

static bool cst816d_get_irq_asserted(Object *obj, Error **errp)
{
    return timer_pending(CST816D(obj)->irq_timer);
}

static bool cst816d_supported(uint8_t reg)
{
    return (reg >= 1 && reg <= 6) || reg == 0xa7 ||
        reg == 0xfa || reg == 0xfe;
}

static int cst816d_send(I2CSlave *i2c, uint8_t data)
{
    CST816DState *s = CST816D(i2c);

    if (!cst816d_ready(s)) {
        return -1;
    }
    if (s->need_pointer) {
        if (!cst816d_supported(data)) {
            return -1;
        }
        s->pointer = data;
        s->need_pointer = false;
        return 0;
    }
    switch (s->pointer) {
    case 0xfa:
        s->irq_ctl = data;
        break;
    case 0xfe:
        s->dis_auto_sleep = data;
        break;
    default:
        return -1;
    }
    s->pointer++;
    return 0;
}

static uint8_t cst816d_recv(I2CSlave *i2c)
{
    CST816DState *s = CST816D(i2c);
    uint8_t reg;

    if (!cst816d_ready(s)) {
        return 0xff;
    }
    reg = s->pointer++;
    if (reg >= 1 && reg <= 6) {
        return s->snapshot[reg - 1];
    }
    switch (reg) {
    case 0xa7:
        return 0xb6;
    case 0xfa:
        return s->irq_ctl;
    case 0xfe:
        return s->dis_auto_sleep;
    default:
        return 0xff;
    }
}

static int cst816d_event(I2CSlave *i2c, enum i2c_event event)
{
    CST816DState *s = CST816D(i2c);

    switch (event) {
    case I2C_START_SEND:
    case I2C_START_RECV:
        if (!cst816d_ready(s)) {
            return -1;
        }
        if (event == I2C_START_SEND) {
            s->need_pointer = true;
        } else {
            memcpy(s->snapshot, s->report, sizeof(s->snapshot));
            s->report_reads++;
        }
        break;
    case I2C_START_SEND_ASYNC:
        return -1;
    default:
        break;
    }
    return 0;
}

static void cst816d_reset(DeviceState *dev)
{
    CST816DState *s = CST816D(dev);

    memset(s->report, 0, sizeof(s->report));
    memset(s->snapshot, 0, sizeof(s->snapshot));
    s->pointer = 0;
    s->need_pointer = true;
    s->irq_ctl = 0;
    s->dis_auto_sleep = 0;
    s->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000000;
    timer_del(s->irq_timer);
    qemu_set_irq(s->irq, 1);
}

static void cst816d_reset_pin(void *opaque, int n, int level)
{
    CST816DState *s = opaque;

    if (!level) {
        cst816d_reset(DEVICE(s));
        s->reset_asserted = true;
    } else if (s->reset_asserted) {
        s->reset_asserted = false;
        s->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000000;
    }
}

static void cst816d_init(Object *obj)
{
    CST816DState *s = CST816D(obj);
    s->irq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cst816d_irq_release, s);
    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    qdev_init_gpio_in_named(DEVICE(obj), cst816d_reset_pin, "reset", 1);
}

static void cst816d_finalize(Object *obj)
{
    timer_free(CST816D(obj)->irq_timer);
}

static void cst816d_realize(DeviceState *dev, Error **errp)
{
    cst816d_reset(dev);
}

static const VMStateDescription cst816d_vmstate = {
    .name = TYPE_CST816D,
    .unmigratable = 1,
};

static void cst816d_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = cst816d_event;
    sc->send = cst816d_send;
    sc->recv = cst816d_recv;
    dc->realize = cst816d_realize;
    device_class_set_legacy_reset(dc, cst816d_reset);
    dc->vmsd = &cst816d_vmstate;
    dc->desc = "CST816D bounded board-firmware profile";
    object_class_property_add_str(klass, "touch", NULL, cst816d_set_touch);
    object_class_property_set_description(klass, "touch",
        "Raw press:X:Y, move:X:Y or release:X:Y report; decimal 12-bit "
        "coordinates, no gesture recognition or coordinate transformation");
    object_class_property_add(klass, "report-reads", "uint64",
                              cst816d_get_report_reads, NULL, NULL, NULL);
    object_class_property_set_description(klass, "report-reads",
        "Host observation: read transactions that snapshotted the report, "
        "counted across device reset");
    object_class_property_add_bool(klass, "irq-asserted",
                                   cst816d_get_irq_asserted, NULL);
    object_class_property_set_description(klass, "irq-asserted",
        "Host observation: the 1 ms active-low report pulse is in progress");
}

static const TypeInfo cst816d_info = {
    .name = TYPE_CST816D,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(CST816DState),
    .instance_init = cst816d_init,
    .instance_finalize = cst816d_finalize,
    .class_init = cst816d_class_init,
};

static void cst816d_register_types(void)
{
    type_register_static(&cst816d_info);
}
type_init(cst816d_register_types)
