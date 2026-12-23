/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_PWM_H
#define HW_RP2350_PWM_H
#include "hw/core/qdev.h"

/* Settle a channel before observing its IO/pad output on the emulation thread. */
void rp2350_pwm_refresh(DeviceState *dev, unsigned channel);
/* Initial/query value for config-valid[2*slice+channel], emulation thread only.
 * Running nonconstant free-mode control state, not pin/frequency/PLL proof. */
bool rp2350_pwm_config_valid(DeviceState *dev, unsigned channel);
#endif
