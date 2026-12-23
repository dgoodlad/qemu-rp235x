/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SSI_RP2350_SPI_H
#define HW_SSI_RP2350_SPI_H

#include "hw/core/sysbus.h"
#include "hw/ssi/ssi.h"
#include "qom/object.h"

#define TYPE_RP2350_SPI "rp2350-spi"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350SPI, RP2350_SPI)

/* Separate level and output-enable vectors; no pad/mux policy here. */
enum {
    RP2350_SPI_SCK, RP2350_SPI_FSS, RP2350_SPI_TX,
    RP2350_SPI_SCK_OE, RP2350_SPI_FSS_OE, RP2350_SPI_TX_OE,
    RP2350_SPI_BSY, RP2350_SPI_OUTPUTS
};

/* Intrinsic PL022 handshake, not the RP2350 wrapper's credit pulses. */
enum {
    RP2350_SPI_TX_SINGLE, RP2350_SPI_TX_BURST,
    RP2350_SPI_RX_SINGLE, RP2350_SPI_RX_BURST,
    RP2350_SPI_DMA_OUTPUTS
};
enum {
    RP2350_SPI_TX_CLEAR, RP2350_SPI_RX_CLEAR, RP2350_SPI_DMA_INPUTS
};

/* BQL-owned, write-only byte endpoint. Admission must exclude pin observers.
 * Partial receives elapsed mode3 half-edges, not a prematurely completed byte.
 */
SSIBus *rp2350_spi_byte_bus(DeviceState *dev);
void rp2350_spi_byte_endpoint(DeviceState *dev, void *opaque,
                             bool (*admit)(void *),
                             void (*partial)(void *, uint8_t, unsigned));
void rp2350_spi_observe(DeviceState *dev);
/* Configuration epochs exclude ordinary wire levels and SPI register polling. */
void rp2350_spi_invalidate(DeviceState *dev);
uint64_t rp2350_spi_route_epoch(DeviceState *dev);
/* RP-local QOM setter interposition; preserve link getter/opaque/ownership. */
ObjectPropertyAccessor *rp2350_spi_watch_gpio(DeviceState *dev, const char *name,
    unsigned count, ObjectPropertyAccessor *setter);

#endif
