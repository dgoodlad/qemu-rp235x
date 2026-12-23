/*
 * ES8311 register-storage profile, not an audio codec.
 *
 * Enough for firmware that puts the codec in standby through REG00 and REG0D
 * and reads them back. It stores registers 0x00..0x45 and 0xFD..0xFF with
 * auto-increment; reset values are the user guide's for REG00 (0x1F) and
 * REG0D (0xFC) and the chip id (0xFD = 0x83, 0xFE = 0x11). Other reset values
 * are a profile convention (0). No clocks, DAC/ADC or I2S are modelled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "qemu/module.h"
#include "migration/vmstate.h"

#define TYPE_ES8311 "es8311"
OBJECT_DECLARE_SIMPLE_TYPE(ES8311State, ES8311)

struct ES8311State {
    I2CSlave parent_obj;
    uint8_t regs[256];
    uint8_t pointer;
    bool need_pointer;
};

static bool es8311_supported(uint8_t reg)
{
    return reg <= 0x45 || reg >= 0xfd;
}

static void es8311_reset(DeviceState *dev)
{
    ES8311State *s = ES8311(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[0x00] = 0x1f;
    s->regs[0x0d] = 0xfc;
    s->regs[0xfd] = 0x83;
    s->regs[0xfe] = 0x11;
    s->pointer = 0;
    s->need_pointer = true;
}

static int es8311_send(I2CSlave *i2c, uint8_t data)
{
    ES8311State *s = ES8311(i2c);

    if (s->need_pointer) {
        if (!es8311_supported(data)) {
            return -1;
        }
        s->pointer = data;
        s->need_pointer = false;
        return 0;
    }
    if (!es8311_supported(s->pointer) || s->pointer >= 0xfd) {
        return -1;
    }
    s->regs[s->pointer++] = data;
    return 0;
}

static uint8_t es8311_recv(I2CSlave *i2c)
{
    ES8311State *s = ES8311(i2c);
    uint8_t reg = s->pointer++;

    return es8311_supported(reg) ? s->regs[reg] : 0xff;
}

static int es8311_event(I2CSlave *i2c, enum i2c_event event)
{
    ES8311State *s = ES8311(i2c);

    if (event == I2C_START_SEND) {
        s->need_pointer = true;
    } else if (event == I2C_START_SEND_ASYNC) {
        return -1;
    }
    return 0;
}

static const VMStateDescription es8311_vmstate = {
    .name = TYPE_ES8311,
    .unmigratable = 1,
};

static void es8311_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = es8311_event;
    sc->send = es8311_send;
    sc->recv = es8311_recv;
    device_class_set_legacy_reset(dc, es8311_reset);
    dc->vmsd = &es8311_vmstate;
    dc->desc = "ES8311 register-storage profile";
}

static const TypeInfo es8311_info = {
    .name = TYPE_ES8311,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(ES8311State),
    .class_init = es8311_class_init,
};

static void es8311_register_types(void)
{
    type_register_static(&es8311_info);
}
type_init(es8311_register_types)
