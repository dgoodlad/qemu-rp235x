/*
 * FT6336U bounded board-firmware profile, not full chip emulation.
 *
 * Profile of Waveshare RP2350-Touch-LCD-3.5:
 * single-point report registers 0x02..0x06, chip id 0xA3 = 0x64 and G_MODE
 * 0xA4. G_MODE 0 holds INT low while a finger is down; any other value
 * pulses INT for 1 ms per report. One finger, no gestures, no multi-touch,
 * no power modes, no firmware/factory registers (they NACK).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/ft6336u.h"
#include "hw/core/irq.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"

struct FT6336UState {
    I2CSlave parent_obj;
    qemu_irq irq;
    QEMUTimer *irq_timer;
    /* TD_STATUS, P1_XH, P1_XL, P1_YH, P1_YL. */
    uint8_t report[5];
    uint8_t snapshot[5];
    uint8_t pointer;
    uint8_t g_mode;
    bool need_pointer;
    bool down;
    bool reset_asserted;
    int64_t ready_ns;
    uint64_t report_reads;
};

static bool ft6336u_ready(FT6336UState *s)
{
    return !s->reset_asserted &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->ready_ns;
}

static void ft6336u_update_irq(FT6336UState *s)
{
    /* Active low. Level mode follows contact; pulse mode follows the timer. */
    bool low = timer_pending(s->irq_timer) || (s->g_mode == 0 && s->down);

    qemu_set_irq(s->irq, !low);
}

static void ft6336u_irq_release(void *opaque)
{
    ft6336u_update_irq(opaque);
}

bool ft6336u_report(FT6336UState *s, unsigned event, unsigned x, unsigned y)
{
    if (event > 2 || x > 0xfff || y > 0xfff || !ft6336u_ready(s)) {
        return false;
    }
    /* Event flag: 0 press down, 1 lift up, 2 contact. */
    s->down = event != 1;
    s->report[0] = s->down ? 1 : 0;
    s->report[1] = (event << 6) | (x >> 8);
    s->report[2] = x;
    s->report[3] = y >> 8;
    s->report[4] = y;
    if (s->g_mode != 0) {
        timer_mod(s->irq_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
    ft6336u_update_irq(s);
    return true;
}

static void ft6336u_set_touch(Object *obj, const char *value, Error **errp)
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
    if (!ft6336u_report(FT6336U(obj), event, x, y)) {
        error_setg(errp, "FT6336U is in reset or reset settling");
    }
    return;

invalid:
    error_setg(errp, "touch expects press:X:Y, move:X:Y or release:X:Y; "
               "X and Y must be decimal integers in 0..4095");
}

static void ft6336u_get_report_reads(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    visit_type_uint64(v, name, &FT6336U(obj)->report_reads, errp);
}

static bool ft6336u_get_irq_asserted(Object *obj, Error **errp)
{
    FT6336UState *s = FT6336U(obj);

    return timer_pending(s->irq_timer) || (s->g_mode == 0 && s->down);
}

static bool ft6336u_supported(uint8_t reg)
{
    return (reg >= 2 && reg <= 6) || reg == 0xa3 || reg == 0xa4;
}

static int ft6336u_send(I2CSlave *i2c, uint8_t data)
{
    FT6336UState *s = FT6336U(i2c);

    if (!ft6336u_ready(s)) {
        return -1;
    }
    if (s->need_pointer) {
        if (!ft6336u_supported(data)) {
            return -1;
        }
        s->pointer = data;
        s->need_pointer = false;
        return 0;
    }
    if (s->pointer != 0xa4) {
        return -1;
    }
    s->g_mode = data;
    s->pointer++;
    ft6336u_update_irq(s);
    return 0;
}

static uint8_t ft6336u_recv(I2CSlave *i2c)
{
    FT6336UState *s = FT6336U(i2c);
    uint8_t reg;

    if (!ft6336u_ready(s)) {
        return 0xff;
    }
    reg = s->pointer++;
    if (reg >= 2 && reg <= 6) {
        return s->snapshot[reg - 2];
    }
    switch (reg) {
    case 0xa3:
        return 0x64;
    case 0xa4:
        return s->g_mode;
    default:
        return 0xff;
    }
}

static int ft6336u_event(I2CSlave *i2c, enum i2c_event event)
{
    FT6336UState *s = FT6336U(i2c);

    switch (event) {
    case I2C_START_SEND:
    case I2C_START_RECV:
        if (!ft6336u_ready(s)) {
            return -1;
        }
        if (event == I2C_START_SEND) {
            s->need_pointer = true;
        } else {
            /* A burst read is one consistent report. */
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

static void ft6336u_reset(DeviceState *dev)
{
    FT6336UState *s = FT6336U(dev);

    memset(s->report, 0, sizeof(s->report));
    memset(s->snapshot, 0, sizeof(s->snapshot));
    /* Lift report: no finger. */
    s->report[1] = s->snapshot[1] = 0xc0;
    s->pointer = 0;
    s->need_pointer = true;
    /* Datasheet default: pulse (trigger) mode until the host selects 0. */
    s->g_mode = 1;
    s->down = false;
    s->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000000;
    timer_del(s->irq_timer);
    qemu_set_irq(s->irq, 1);
}

static void ft6336u_reset_pin(void *opaque, int n, int level)
{
    FT6336UState *s = opaque;

    if (!level) {
        ft6336u_reset(DEVICE(s));
        s->reset_asserted = true;
    } else if (s->reset_asserted) {
        s->reset_asserted = false;
        s->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000000;
    }
}

static void ft6336u_init(Object *obj)
{
    FT6336UState *s = FT6336U(obj);

    s->irq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ft6336u_irq_release, s);
    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    qdev_init_gpio_in_named(DEVICE(obj), ft6336u_reset_pin, "reset", 1);
}

static void ft6336u_finalize(Object *obj)
{
    timer_free(FT6336U(obj)->irq_timer);
}

static void ft6336u_realize(DeviceState *dev, Error **errp)
{
    ft6336u_reset(dev);
}

static const VMStateDescription ft6336u_vmstate = {
    .name = TYPE_FT6336U,
    .unmigratable = 1,
};

static void ft6336u_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = ft6336u_event;
    sc->send = ft6336u_send;
    sc->recv = ft6336u_recv;
    dc->realize = ft6336u_realize;
    device_class_set_legacy_reset(dc, ft6336u_reset);
    dc->vmsd = &ft6336u_vmstate;
    dc->desc = "FT6336U bounded board-firmware profile";
    object_class_property_add_str(klass, "touch", NULL, ft6336u_set_touch);
    object_class_property_set_description(klass, "touch",
        "Raw press:X:Y, move:X:Y or release:X:Y report; decimal 12-bit "
        "coordinates, one finger, no coordinate transformation");
    object_class_property_add(klass, "report-reads", "uint64",
                              ft6336u_get_report_reads, NULL, NULL, NULL);
    object_class_property_set_description(klass, "report-reads",
        "Host observation: read transactions that snapshotted the report, "
        "counted across device reset");
    object_class_property_add_bool(klass, "irq-asserted",
                                   ft6336u_get_irq_asserted, NULL);
    object_class_property_set_description(klass, "irq-asserted",
        "Host observation: INT is held or pulsed low");
}

static const TypeInfo ft6336u_info = {
    .name = TYPE_FT6336U,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(FT6336UState),
    .instance_init = ft6336u_init,
    .instance_finalize = ft6336u_finalize,
    .class_init = ft6336u_class_init,
};

static void ft6336u_register_types(void)
{
    type_register_static(&ft6336u_info);
}
type_init(ft6336u_register_types)
