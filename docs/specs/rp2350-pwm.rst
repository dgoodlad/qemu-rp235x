.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 PWM
==========

The PWM block is at ``0x400a8000`` and follows RP2350 datasheet section 12.5.
It has 12 slices with two channels each, and raises IRQs 8 and 9.

Supported: free-running and B-input modes, trailing-edge and phase-correct
counting, inversion, double-buffered CC and TOP, the 8.4 fractional divider,
phase advance and retard, and both interrupt groups.

GPIO0 to 31 repeat slices 0 to 7; GPIO32 to 47 repeat slices 8 to 11. Even pins
are channel A and odd pins channel B.

Details and limits:

* CC = 0 is always low, and CC = TOP + 1 always high, before inversion.
* CC and TOP written while a slice runs take effect at the next wrap.
* DIV = 0 divides by 256.
* Edges are rounded up to whole nanoseconds. The rounding error does not add up.
* Restarting a slice or changing the system clock restarts the clock phase.
* Setting PH_ADV and PH_RET together, or PH_ADV while DIV is 1, faults. So does
  a DIV with an integer part of 0 and a fraction.
* DMA requests from PWM are not connected.

Lazy evaluation
---------------

A running slice costs no host time while nobody watches it. Reading a counter,
an interrupt flag or a pin first brings the slice up to date. A device that
needs a callback for every edge must request it with the pad's
``edge-demand`` line, and withdraw the request when it stops watching.

``config-valid[24]`` tells board parts whether a channel is running with a
changing output, without producing edges. The camera uses it as a sign that its
clock is on. It says nothing about frequency.
