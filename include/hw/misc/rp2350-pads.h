/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_PADS_H
#define HW_RP2350_PADS_H
#include "hw/core/qdev.h"

typedef struct RP2350PinSnapshot {
    uint32_t state;
    uint64_t generation;
    int64_t virtual_ns;
} RP2350PinSnapshot;

/* Call on the emulation thread, including synchronously from digital-state. */
RP2350PinSnapshot rp2350_pad_snapshot(DeviceState *dev, unsigned pin);
void rp2350_pad_bind_io(DeviceState *pads, DeviceState *io);
/* Aggregate all edge-requiring consumers of this pin before calling. */
void rp2350_pad_set_edge_demand(DeviceState *pads, unsigned pin, bool needed);
#endif
