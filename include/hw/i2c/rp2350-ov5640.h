/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_I2C_RP2350_OV5640_H
#define HW_I2C_RP2350_OV5640_H

#include "hw/i2c/i2c.h"
#include "qemu/notify.h"

#define TYPE_RP2350_OV5640 "rp2350-ov5640"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350OV5640, RP2350_OV5640)

typedef struct RP2350OV5640Snapshot {
    bool stream_enabled, pwdn, xclk_valid, ready;
    uint16_t width, height;
    uint8_t format_control, isp_format;
    int64_t ready_at_ns;
} RP2350OV5640Snapshot;

/* Main-loop/BQL only, read-only and without timers or edge demand.
 * stream_enabled is 3008[7:6]==0, not proof of physical sensor output.
 * ready preserves the bounded SCCB availability predicate. ready_at_ns is
 * max(clock/reset settling), absolute QEMU_CLOCK_VIRTUAL ns. A consumer may
 * arm that deadline only with stream_enabled && !pwdn && xclk_valid.
 */
RP2350OV5640Snapshot rp2350_ov5640_snapshot(DeviceState *dev);

/* Subscribe, then query. Synchronous callbacks receive dev after state has
 * changed; passage of time alone does not notify. Callbacks may query, but
 * must not mutate sensor state or subscriptions. Hold a device reference and
 * use notifier_remove() before releasing it or destroying the observer.
 */
void rp2350_ov5640_add_notifier(DeviceState *dev, Notifier *notifier);

#endif
