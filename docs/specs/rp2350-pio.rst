.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 PIO
==========

The model has three PIO blocks of four state machines each. It follows RP2350
datasheet chapter 11. One fabric device steps all three blocks together, so
instructions that act on a neighbouring block see it in the same cycle.

What works
----------

* All nine instructions with delays, side-set and autopush/autopull
* Both FIFOs, joined FIFOs, and the RP2350's indexed RX FIFO modes
* Interrupt flags across blocks, and two interrupt lines per block
* GPIOBASE windows onto 48 pins, sticky output and inline output enable
* Forced instructions written to SMx_INSTR
* DMA requests, with one request per free slot or waiting word
* Security: a block belongs to one security state, and blocks in different
  states cannot signal each other
* ACCESSCTRL checks on every register alias

Where the datasheet is silent
-----------------------------

* A taken jump written to SMx_INSTR drops the instruction the state machine was
  stalled on (section 11.5.7). A ``MOV EXEC`` or ``OUT EXEC`` written during a stall
  runs after the stalled instruction finishes. The datasheet does not cover
  that case.
* Autopull refills an empty OSR on every cycle except those of OUT and PULL
  (section 11.5.4.2). An OUT written to SMx_INSTR leaves the refill to the state
  machine's own next cycle. That was measured: see
  :doc:`rp2350-measurements`. Any other instruction written to SMx_INSTR still
  refills at once, which was not measured.
* A reserved instruction encoding stalls the state machine. ``-d guest_errors``
  logs it once each time.
* Input synchronisers take two cycles. Metastability is not modelled.
* While a DMA channel owns a FIFO, other accesses to that FIFO raise a bus error.

Limits
------

* While ``irq wait`` stalls, SMx_ADDR shows that instruction. A measured A4 chip
  showed the next one.
* Code that forces instructions while a state machine runs can race its clock,
  as the Pico SDK's ``pio_sm_drain_tx_fifo()`` does. The outcome then depends on
  the ``-icount`` shift and on QEMU's random numbers, which also decide XIP cache
  replacement. At ``shift=3``, ``pio_i2c_bus_scan`` hung in 3 of 28 runs. ``-seed N``
  makes a run repeatable: of seeds 1 to 14, only 6 and 11 hung. With
  ``quick-mode=on`` the PIO also runs up to 256 cycles at once, and the scan hangs.
* All three blocks run from the system clock. Each may be gated, but not run at a
  different rate.
* A state machine in an indexed RX FIFO mode raises no DMA requests, for its TX
  FIFO either. A DMA channel that feeds it waits forever.
* HSTX is absent. The model exposes the pins HSTX would read as
  ``hstx-source`` outputs.
* Resetting a PIO block while DMA requests are outstanding blocks those requests
  until a chip-level reset.

Host speed
----------

A PIO cycle is expensive to emulate, so the model avoids work it can prove
invisible. Idle blocks cost nothing: the model computes elapsed cycles when
something next touches them.

``quick-mode=on`` also skips stretches where running programs change nothing
visible: delays, stalls and counted loops. ``pio-skip-backoff=on`` makes it try
less often while pins change on almost every cycle.

In the default profile each cycle has its own timer event. ``pio-coalesce``
changes that while core 1 is powered off:

``off``
  The reference. Every cycle runs at its own time.
``shadow``
  Runs the reference, and checks what ``skip`` would have predicted.
``skip``
  Predicts a stretch without visible effects and runs its cycles together, before
  anything can look at them. QEMU stops with exit status 3 if a prediction was
  wrong.
``lookahead``
  Like ``skip``, but runs quiet stretches in one step. Faster. An error in
  that step gives a wrong result without stopping QEMU.
``lookahead-check``
  Runs ``lookahead`` and replays every skipped cycle on a copy. QEMU stops on
  a difference. About as slow as ``skip``.

These modes need ``-icount`` with ``sleep=off``, and are exploratory. While
``skip`` or ``lookahead`` is active, stop the VM before reading PIO state from
QMP, gdb or qtest; QEMU stops with an error otherwise.

``pio-coalesce-cap`` limits the length of one stretch. ``pio-coalesce-mutant``
breaks a rule on purpose for the tests.

``/machine/pio`` has a ``coalesce-stats`` property with counters as JSON, and
QEMU prints them at exit unless ``pio-coalesce`` is ``off``. A ``PIO-COALESCE-DIVERGE`` line names the check that
failed.

Trace events
------------

``rp2350_pio_observe`` reports each change of pins, interrupt flags and FIFO
levels at its own cycle in every mode. The per-cycle events ``rp2350_pio_edge``,
``_sync``, ``_divider``, ``_exec`` and ``_input`` are missing for cycles that
``quick-mode`` or ``lookahead`` skipped.

For board code
--------------

``include/hw/misc/rp2350-pio.h`` declares the interface. The main points:

* Connect the system clock to the fabric, not to the blocks.
* ``rp2350_pio_request_attach()`` connects one FIFO's request to a DMA
  controller. Attach each request once, when the board is built.
* ``rp2350_pio_set_security()`` sets a block's security state and pin mask. Call
  it with the BQL held.

Test fixture
------------

The machine ``rp2350-pio-fixture`` holds one PIO block, or three, without a CPU.
Its control registers start at ``0x10000000``. All are 32 bits wide.

============= =====================================================
Offset        Register
============= =====================================================
0x00, 0x30    Input pins 31:0 and 47:32
0x04, 0x34    Output levels
0x08, 0x38    Output enables
0x0c          Clock frequency in Hz; 0 stops the clock
0x10          Any write resets every block
0x14          Number of recorded pin changes
0x18          Record to show
0x1c, 0x20    That record's time in ns, low and high
0x24, 0x28    Its levels and output enables, pins 31:0
0x2c          Set when the recorder overflowed
0x3c, 0x40    Its levels and output enables, pins 47:32
0x44          Interrupt lines 0 and 1
0x48          HSTX source levels
============= =====================================================

The source of ``hw/arm/rp2350-pio-fixture.c`` documents registers for changing
the clock or an input at an exact time.

Tests
-----

``tests/functional/rp2350-pio-*-test.py`` and ``rp2350-time-paths-test.py`` compare
the faster modes with the reference and check the rules above. Set ``QEMU`` to
the binary under test.
