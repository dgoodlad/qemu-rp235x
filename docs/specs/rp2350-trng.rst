.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 TRNG
===========

The TRNG is at ``0x400f0000`` and raises IRQ 39. Registers follow RP2350
datasheet section 12.12 and tables 1372 to 1388, corrected by
:doc:`rp2350-measurements`.

**This model is not a source of evidence about the chip's randomness.** Its
output comes from QEMU's guest random generator: the host's, or a repeatable
one with ``-seed``.

Registers
---------

* A set bit in IMR masks an interrupt. Table 1373 says so, and the chip agrees;
  the text of section 12.12.3 says the opposite.
* ICR clears bits 0, 2 and 3. An autocorrelation failure, bit 1, clears only
  with a reset.
* Reading EHR_DATA5 consumes the block and starts the next one.
* Clearing the interrupt does not discard the block.
* RNG_VERSION, BUSY, DEBUG_EN_INPUT and RST_BITS_COUNTER behave as measured.
* The BIST counters read 0.
* CONFIG is stored and has no effect.
* While the TRNG is held in reset, reads return reset values and writes are
  dropped.

Timing
------

A block takes ``192 * (SAMPLE_CNT1 + 1) + 43`` system clocks with the von
Neumann stage bypassed, and four times the first term with it on. This fits the
two settings measured on a chip. The factor of four is the expected cost for an
unbiased source; its use for other settings is an extrapolation.

Health tests
------------

By default every health test passes. There are two ways to make them fail.

``/machine/trng`` has an input, ``health-failure[3]``, that fails the
autocorrelation, CRNGT and von Neumann tests. Test code can raise it. Four
failed autocorrelation trials in a row stop the TRNG until reset. The other
two failures discard the block and try again.

``-global rp2350-trng.measured-health=on`` fails the autocorrelation test at
sample counts where a chip is known, or expected, to stall. It exists to catch
firmware that chooses too low a count. It does not predict failure rates.

=============================== =========== ====== =========================
Cores                           SAMPLE_CNT1 Result Basis
=============================== =========== ====== =========================
All halted, for example in WFI  up to 25    fails  Reported: the Embassy
                                                   driver's notes say 25
                                                   never completes
\                               26 to 33    fails  Extrapolated
\                               34 to 99    passes Extrapolated, through the
                                                   Embassy notes' timing at 50
\                               100 up      passes Reported: the same notes
                                                   give times at 100 to 1000
Any core running                up to 25    fails  Mixed: an A2 chip failed
                                                   twice in two tries, and
                                                   firmware on an A4 board
                                                   stalled on 2 boots in 10.
                                                   Two other A4 boots were
                                                   fast, and the Embassy notes
                                                   say 25 works
\                               26 to 199   passes Extrapolated
\                               200 up      passes Observed: more than 30
                                                   boots of firmware on an A4
                                                   board
=============================== =========== ====== =========================

The result depends only on the registers and on whether a core runs, so a run
repeats exactly. A chip near these limits passes sometimes and fails sometimes.
