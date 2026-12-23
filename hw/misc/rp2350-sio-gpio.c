/* RP2350 shared SIO GPIO latches, datasheet tables 21--36.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/rp2350-sio-gpio.h"
#include "hw/core/irq.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"

OBJECT_DECLARE_SIMPLE_TYPE(RP2350SIOGPIO, RP2350_SIO_GPIO)

struct RP2350SIOGPIO {
    SysBusDevice parent;
    uint32_t out[2], oe[2];
    qemu_irq pins[64], enables[64];
};

static void sio_publish(RP2350SIOGPIO *s)
{
    for (unsigned n = 0; n < 64; n++) {
        qemu_set_irq(s->pins[n], (s->out[n / 32] >> (n % 32)) & 1);
        qemu_set_irq(s->enables[n], (s->oe[n / 32] >> (n % 32)) & 1);
    }
}

MemTxResult rp2350_sio_gpio_read(DeviceState *dev, hwaddr offset,
                               uint64_t *data, uint32_t mask)
{
    RP2350SIOGPIO *s = RP2350_SIO_GPIO(dev);
    unsigned hi = (offset >> 2) & 1;

    if (offset < 0x10 || offset >= 0x50 || (offset & 3)) {
        return MEMTX_DECODE_ERROR;
    }
    /* SET/CLR/XOR are WO: zero is an explicit model read convention. */
    *data = (offset & 0x18) == 0x10 ?
            ((offset & 0x20) ? s->oe[hi] : s->out[hi]) & mask : 0;
    return MEMTX_OK;
}

void rp2350_sio_gpio_update(DeviceState *dev, bool oe, RP2350SIOWrite op,
                            uint64_t data, uint64_t mask)
{
    RP2350SIOGPIO *s = RP2350_SIO_GPIO(dev);
    uint32_t *reg = oe ? s->oe : s->out;
    uint64_t value = reg[0] | (uint64_t)reg[1] << 32;

    mask &= UINT64_C(0xff00ffffffffffff);
    data &= mask;
    switch (op) {
    case RP2350_SIO_PUT:
        value = (value & ~mask) | data;
        break;
    case RP2350_SIO_SET:
        value |= data;
        break;
    case RP2350_SIO_CLR:
        value &= ~data;
        break;
    case RP2350_SIO_XOR:
        value ^= data;
        break;
    }
    reg[0] = value;
    reg[1] = value >> 32;
    sio_publish(s);
}

MemTxResult rp2350_sio_gpio_write(DeviceState *dev, hwaddr offset,
                                uint32_t data, uint32_t mask)
{
    unsigned shift = offset & 4 ? 32 : 0;

    if (offset < 0x10 || offset >= 0x50 || (offset & 3)) {
        return MEMTX_DECODE_ERROR;
    }
    rp2350_sio_gpio_update(dev, offset >= 0x30, ((offset - 0x10) % 0x20) / 8,
                           (uint64_t)data << shift, (uint64_t)mask << shift);
    return MEMTX_OK;
}

static void sio_reset(Object *obj, ResetType type)
{
    RP2350SIOGPIO *s = RP2350_SIO_GPIO(obj);

    memset(s->out, 0, sizeof(s->out));
    memset(s->oe, 0, sizeof(s->oe));
    sio_publish(s);
}

static void sio_init(Object *obj)
{
    RP2350SIOGPIO *s = RP2350_SIO_GPIO(obj);

    qdev_init_gpio_out_named(DEVICE(s), s->pins, "out", 64);
    qdev_init_gpio_out_named(DEVICE(s), s->enables, "oe", 64);
}

static void sio_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = sio_reset;
}

static const TypeInfo sio_info = {
    .name = TYPE_RP2350_SIO_GPIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350SIOGPIO),
    .instance_init = sio_init,
    .class_init = sio_class_init,
};

static void sio_register_types(void)
{
    type_register_static(&sio_info);
}

type_init(sio_register_types)
