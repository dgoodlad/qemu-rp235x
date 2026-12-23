/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_XIP_IMAGE_H
#define HW_RP2350_XIP_IMAGE_H

#include "hw/core/qdev.h"

/* RP2350-only ROMD shortcut. A NULL destination queries current admission.
 * Return the number of valid bytes in this 4 MiB ATRANS pane, or zero when
 * the named read-only flash/controller configuration cannot supply an image.
 */
unsigned rp2350_qmi_image(DeviceState *dev, unsigned pane, uint8_t *destination);
bool rp2350_flash_image(DeviceState *dev, uint32_t address,
                        uint8_t *destination, unsigned length);
bool rp2350_xip_image_allowed(DeviceState *dev, bool secure);

#endif
