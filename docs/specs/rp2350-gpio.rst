.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 GPIO: SIO, pin functions, pads and interrupts
====================================================

This page covers SIO GPIO (RP2350 datasheet section 3.1), the bank 0 function
select and pad controls (sections 9.5 to 9.11) and GPIO security (10.6.1).

SIO
---

OUT and OE are shared by both cores. SET, CLR and XOR are atomic and read as
zero. Non-secure code sees and changes only the pins its mask allows.

``PERI_NONSEC`` is stored per core and resets with SIO. The blocks it delegates,
the interpolators and TMDS, are absent.

The GPIO coprocessor has every instruction in the datasheet's Tables 109 to
113. The reserved ones raise a NOCP fault. The model ignores a write to a pin
above 63 or to a register index above 1, which the datasheet leaves open.

Pin functions
-------------

Bank 0 supports SPI (function 1), UART (2, and 11 on the pins that have it),
I2C (3), PWM (4), SIO (5), PIO0 to PIO2 (6 to 8) and NULL (31). Selecting
another function raises a bus error. OUTOVER, OEOVER, INOVER and IRQOVER apply
as documented.

A UART pin stores its function but carries no signal: it does not drive its
output, and UART0 does not read it.

A Non-secure pin cannot use a Secure peripheral. Its function becomes NULL.

Pads
----

* OD turns the driver off. ISO holds the last output, output enable, input
  enable and pulls. Bank 0 inputs reset to disabled.
* In bank 0, drive strength, Schmitt trigger and slew rate are stored and have
  no effect. Changing them on the QSPI pads raises a bus error, and so does
  changing VOLTAGE_SELECT.
* There is no voltage and no contention: a level from outside the chip always
  wins over the chip's own driver.

What a pin reads when nothing outside the chip drives it depends on the board.
``rp2350-pico2`` has no parts, so there the pin itself decides:

* If the pad drives the pin, the input reads the driven level.
* Otherwise a pull-up reads high and a pull-down reads low. With both pulls set
  the pin keeps its present level, as the datasheet's bus keeper does.
* With neither, the pin floats. The datasheet gives no level; the model reads
  low.
* The high input register also holds the QSPI pins, which do not follow their
  pulls. Reading it raises a bus error unless ``qspi-inputs`` is set.
* PWM levels are computed when they are read. A pin's own PWM output raises its
  GPIO interrupt only when a read finds the level changed, so late or never. A
  PIO program may also see it late or not at all.
* Erratum RP2350-E9, where a pull-down on stepping A2 fails to pull an input
  low, is not modelled, even with ``silicon-profile=a2``.

The Waveshare boards have parts that this model lacks, so there the level of
such a pin is unknown. It reads low whatever its pull, and an output does not
loop back to its input. Setting both pulls on it raises a bus error. So does
reading an input register in which no pin has a level from a modelled part or a
machine option.

Interrupts
----------

Each pin has level-low, level-high, falling and rising events. IRQ 21 is Secure
and IRQ 22 is Non-secure on each core. The dormant-wake outputs exist, but no
oscillator wakes from them. The QSPI bank has no interrupts.

At reset release the current level becomes the starting point; it is not an
edge.

Watching pins from the host
---------------------------

``/machine/pads0`` publishes every pad change. In C, connect to its
``digital-state[48]`` outputs and call ``rp2350_pad_snapshot()`` from
``include/hw/misc/rp2350-pads.h`` inside the callback. Over QMP, stop the VM
and read ``pin-stateN``, ``pin-generationN`` and ``pin-timeN``.

====== ===========================================================
Bits   Meaning
====== ===========================================================
0, 1   Pad output value, and whether the pad drives it
2, 3   Pin's input level, and whether it comes from outside the chip
4, 5   Input after input-enable, and the effective input-enable
6, 7   ISO and OD
8, 9   Selected peripheral's output and output enable
10, 11 The same after OUTOVER and OEOVER
16-20  FUNCSEL
21-26  OUTOVER, OEOVER and INOVER, two bits each
27, 28 Input after INOVER, and whether bits 3 and 5 are both set
====== ===========================================================

Rules for observers:

* The generation counter counts publications across the bank and never resets.
* A callback must not change GPIO state. Copy the record and defer the work.
* Connecting does not replay current levels. Read all pins once after wiring.
* PWM edges are computed lazily. An observer that needs every edge must raise
  ``edge-demand[pin]`` while connected.
