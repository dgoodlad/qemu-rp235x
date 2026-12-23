/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_RESET_H
#define HW_RP2350_RESET_H

#include "hw/core/qdev.h"

/* RP2350 Table 564: first selected stage restarts the sequence. */
enum {
    PSM_OTP = 1,
    PSM_ROSC = 2,
    PSM_XOSC = 3,
    PSM_RESETS = 4,
    PSM_CLOCKS = 5,
    PSM_BOOTRAM = 9,
    PSM_XIP = 20,
    PSM_SIO = 21,
    PSM_ACCESSCTRL = 22,
    PSM_PROC0 = 23,
};

/* Decode at the watchdog edge; apply only on actual chip reset. */
uint32_t rp2350_powman_watchdog(DeviceState *dev, bool ref_running);
void rp2350_powman_chip_reset(DeviceState *dev, uint32_t cause);
void rp2350_watchdog_chip_reset(DeviceState *dev);

#endif
