/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_IO_H
#define HW_RP2350_IO_H
#include "hw/core/qdev.h"

void rp2350_io_bind_pwm(DeviceState *io, DeviceState *pwm);
void rp2350_io_bind_spi(DeviceState *io, unsigned instance, DeviceState *spi);
bool rp2350_io_panel_route(DeviceState *io);
/* GPIO18/19 routed only to PIO0 and unobserved by IO interrupts/demand. */
bool rp2350_io_pio_panel_route(DeviceState *io);
void rp2350_io_invalidate(DeviceState *io);
void rp2350_io_refresh_pin(DeviceState *io, unsigned pin);
#endif
