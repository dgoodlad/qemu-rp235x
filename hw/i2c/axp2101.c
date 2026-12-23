/*
 * AXP2101 register-storage profile, not a power controller.
 *
 * It stores registers 0x00..0xff with auto-increment, and supplies fixed
 * status and ADC data, enough for firmware that enables the VBUS, VSYS and
 * die ADC channels in REG 30 and samples them. No board creates it; add
 * it with, for example, on the 3.5-inch Waveshare board:
 *   -device axp2101,bus=/rp2350-i2c-peers/i2c,address=0x34
 * That path is for the 3.5-inch board only. On touch-lcd-2 it names the camera
 * bus, so the touch bus would never see the chip.
 * Register meanings and power-on values are from the AXP2101 datasheet V1.0
 * (Waveshare mirror):
 *   REG 00 6.13.2.1 (p25), REG 01 6.13.2.2 (p26), REG 18 6.13.2.14 (p28),
 *   REG 30 6.13.2.30 (p32), REG 34 to 3D 6.13.2.31 to 40 (p32-33),
 *   REG 50 6.13.2.47 (p36), REG 68 6.13.2.66 (p39), REG A4 6.13.2.88 (p45),
 *   ADC scales 6.10 (p23).
 *
 * Every reading is synthetic. None comes from a hardware capture, and no
 * silicon was measured. The board state (VBUS good, battery absent, system on,
 * battery standby with the charger idle: REG 01 = 0x15, a consistent choice
 * from the datasheet's field encodings, not an observed value), VBUS 5000 mV,
 * VSYS 4800 mV, TS and VBAT reading zero, and REG 50 bits 4:2 (eFuse) as 0 are
 * placeholders. Every register not listed above reads 0 at reset, whatever its
 * datasheet default. All registers return to their power-on values on any
 * QEMU system reset, although a real chip keeps them while it has power.
 *
 * The die ADC value 0x1c6a (7274) is chosen to read as 22.0 C under the
 * conversion 22 + (7274 - raw) / 20; the datasheet gives only the 0.1 mV per
 * LSB scale. ADC data read as zero until its channel enable in REG 30 is set,
 * and the conversion is instantaneous. Charger, fuel gauge, regulators,
 * interrupts and the power key are not modelled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "qemu/module.h"
#include "migration/vmstate.h"

#define TYPE_AXP2101 "axp2101"
OBJECT_DECLARE_SIMPLE_TYPE(AXP2101State, AXP2101)

#define REG_STATUS1     0x00
#define REG_STATUS2     0x01
#define REG_GAUGE_CTRL  0x18
#define REG_ADC_ENABLE  0x30
#define REG_VBAT_H      0x34
#define REG_TS_H        0x36
#define REG_VBUS_H      0x38
#define REG_VSYS_H      0x3a
#define REG_TDIE_H      0x3c
#define REG_TDIE_L      0x3d
#define REG_TS_CTRL     0x50
#define REG_BAT_DETECT  0x68
#define REG_PERCENT     0xa4

/* REG 30 enables: VBAT 0, TS 1, VBUS 2, VSYS 3, die 4, GPADC 5. */
#define ADC_ENABLE_MASK 0x3f

struct AXP2101State {
    I2CSlave parent_obj;
    uint8_t regs[256];
    uint8_t pointer;
    bool need_pointer;
};

/* Placeholder 14-bit ADC readings, indexed by the channel's enable bit. */
static uint16_t axp2101_adc_value(unsigned enable_bit)
{
    switch (enable_bit) {
    case 2:
        return 5000;    /* VBUS, 1 mV per LSB */
    case 3:
        return 4800;    /* VSYS, 1 mV per LSB */
    case 4:
        return 0x1c6a;  /* Die, 0.1 mV per LSB */
    default:
        return 0;       /* VBAT: no battery; TS: no sensor */
    }
}

/* Registers 0x34..0x3d are five high/low pairs: VBAT, TS, VBUS, VSYS, die. */
static uint8_t axp2101_read_reg(AXP2101State *s, uint8_t reg)
{
    if (reg >= REG_VBAT_H && reg <= REG_TDIE_L) {
        unsigned channel = (reg - REG_VBAT_H) / 2;
        uint16_t value = (s->regs[REG_ADC_ENABLE] >> channel) & 1 ?
                         axp2101_adc_value(channel) : 0;

        if (reg & 1) {
            return value & 0xff;
        }
        /* REG 34[7:6] and REG 36[7:6] are read-write debug and mode bits. */
        return (s->regs[reg] & 0xc0) | (value >> 8);
    }
    return s->regs[reg];
}

static void axp2101_write_reg(AXP2101State *s, uint8_t reg, uint8_t data)
{
    switch (reg) {
    case REG_STATUS1:
    case REG_STATUS2:
    case REG_PERCENT:
    case REG_VBAT_H + 1:
    case REG_TS_H + 1:
    case REG_VBUS_H:
    case REG_VBUS_H + 1:
    case REG_VSYS_H:
    case REG_VSYS_H + 1:
    case REG_TDIE_H:
    case REG_TDIE_L:
        break;          /* Read-only. */
    case REG_VBAT_H:
    case REG_TS_H:
        s->regs[reg] = data & 0xc0;
        break;
    case REG_ADC_ENABLE:
        s->regs[reg] = data & ADC_ENABLE_MASK;  /* 7:6 read-only zero. */
        break;
    case REG_GAUGE_CTRL:
        s->regs[reg] = data & 0x0f;             /* 7:4 read-only zero. */
        break;
    case REG_TS_CTRL:
        s->regs[reg] = data & 0x1f;             /* 7:5 read-only zero. */
        break;
    case REG_BAT_DETECT:
        s->regs[reg] = data & 0x01;             /* 7:1 read-only zero. */
        break;
    default:
        s->regs[reg] = data;
        break;
    }
}

static void axp2101_reset(DeviceState *dev)
{
    AXP2101State *s = AXP2101(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_STATUS1] = 0x20;        /* VBUS good, battery absent */
    s->regs[REG_STATUS2] = 0x15;        /* On, standby, charge: not charging */
    s->regs[REG_GAUGE_CTRL] = 0x0a;     /* Gauge and cell charger enabled */
    s->regs[REG_ADC_ENABLE] = 0x03;     /* VBAT and TS channels */
    s->regs[REG_TS_H] = 0x80;           /* Low-frequency sampling enabled */
    s->regs[REG_TS_CTRL] = 0x02;        /* 50 uA; eFuse fields 0 */
    s->regs[REG_BAT_DETECT] = 0x01;     /* Battery detection enabled */
    s->pointer = 0;
    s->need_pointer = true;
}

static int axp2101_send(I2CSlave *i2c, uint8_t data)
{
    AXP2101State *s = AXP2101(i2c);

    if (s->need_pointer) {
        s->pointer = data;
        s->need_pointer = false;
        return 0;
    }
    axp2101_write_reg(s, s->pointer++, data);
    return 0;
}

static uint8_t axp2101_recv(I2CSlave *i2c)
{
    AXP2101State *s = AXP2101(i2c);

    return axp2101_read_reg(s, s->pointer++);
}

static int axp2101_event(I2CSlave *i2c, enum i2c_event event)
{
    AXP2101State *s = AXP2101(i2c);

    if (event == I2C_START_SEND) {
        s->need_pointer = true;
    } else if (event == I2C_START_SEND_ASYNC) {
        return -1;
    }
    return 0;
}

static const VMStateDescription axp2101_vmstate = {
    .name = TYPE_AXP2101,
    .unmigratable = 1,
};

static void axp2101_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = axp2101_event;
    sc->send = axp2101_send;
    sc->recv = axp2101_recv;
    device_class_set_legacy_reset(dc, axp2101_reset);
    dc->vmsd = &axp2101_vmstate;
    dc->desc = "AXP2101 register-storage profile";
}

static const TypeInfo axp2101_info = {
    .name = TYPE_AXP2101,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(AXP2101State),
    .class_init = axp2101_class_init,
};

static void axp2101_register_types(void)
{
    type_register_static(&axp2101_info);
}
type_init(axp2101_register_types)
