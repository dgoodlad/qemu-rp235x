/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_I2C_CST816D_H
#define HW_I2C_CST816D_H

#include "hw/i2c/i2c.h"

#define TYPE_CST816D "cst816d"
OBJECT_DECLARE_SIMPLE_TYPE(CST816DState, CST816D)

/*
 * External raw report, not a gesture recognizer. Down=0, Up=1, Contact=2.
 * Returns false for invalid input or while reset/reinitialization is active.
 * See tests/qtest/rp2350-i2c-devices/derivation.md for profile conventions.
 */
bool cst816d_report(CST816DState *s, unsigned event, unsigned x,
                    unsigned y, uint8_t gesture);

#endif
