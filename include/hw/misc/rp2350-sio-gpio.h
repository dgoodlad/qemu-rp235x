/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_SIO_GPIO_H
#define HW_RP2350_SIO_GPIO_H

#include "hw/core/qdev.h"
#include "exec/hwaddr.h"
#include "exec/memattrs.h"

#define TYPE_RP2350_SIO_GPIO "rp2350-sio-gpio"

/* Caller enforces CPU-only SIO access and passes the live security mask. */
MemTxResult rp2350_sio_gpio_read(DeviceState *dev, hwaddr offset,
                               uint64_t *data, uint32_t mask);
MemTxResult rp2350_sio_gpio_write(DeviceState *dev, hwaddr offset,
                                uint32_t data, uint32_t mask);

/* In the order of the registers: OUT, OUT_SET, OUT_CLR, OUT_XOR. */
typedef enum RP2350SIOWrite {
    RP2350_SIO_PUT,
    RP2350_SIO_SET,
    RP2350_SIO_CLR,
    RP2350_SIO_XOR,
} RP2350SIOWrite;

/* Write all 64 bits of OUT or OE at once, as the GPIO coprocessor can. */
void rp2350_sio_gpio_update(DeviceState *dev, bool oe, RP2350SIOWrite op,
                            uint64_t data, uint64_t mask);
#endif
