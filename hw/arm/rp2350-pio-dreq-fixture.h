/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RP2350_PIO_DREQ_FIXTURE_H
#define RP2350_PIO_DREQ_FIXTURE_H

DeviceState *rp2350_pio_dreq_fixture_init(Object *parent, DeviceState **pio,
                                          unsigned count);
void rp2350_pio_dreq_fixture_irq(DeviceState *dev);

#endif
