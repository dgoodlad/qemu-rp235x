/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_I2C_FT6336U_H
#define HW_I2C_FT6336U_H

#include "hw/i2c/i2c.h"

#define TYPE_FT6336U "ft6336u"
OBJECT_DECLARE_SIMPLE_TYPE(FT6336UState, FT6336U)

/*
 * External raw single-point report. Down=0, Up=1, Contact=2.
 * Returns false for invalid input or while reset/reinitialization is active.
 */
bool ft6336u_report(FT6336UState *s, unsigned event, unsigned x, unsigned y);

#endif
