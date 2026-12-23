.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 silicon measurements behind the model
============================================

The RP2350 datasheet does not settle everything the model must decide. This
page lists what was read from real chips, and how the model uses it. Comments
in the source that say "measured" refer to this page.

The A2 results come from one chip on a Pico 2 board, at room temperature,
through the debug port or a program in SRAM. Some results come from an A4 chip.
They show what those chips did. They do not show how every chip behaves.

Identity (A2)
-------------

=================== ==============
Register            Value
=================== ==============
CHIP_ID             ``0x20004927``
PACKAGE_SEL         1 (QFN-60)
PLATFORM            0
GITREF_RP2350       ``0x5a09d5a2``
CPUID               ``0x411fd210``
Boot ROM version    2
=================== ==============

``silicon-profile=a2`` returns this CHIP_ID and GITREF_RP2350. PACKAGE_SEL
follows the board or its ``package`` option instead. The datasheet
says a production chip reads PLATFORM as ASIC, so the model returns 2. The
difference is unexplained. PACKAGE_SEL read 0 while SYSINFO was held in reset.

Resets (A2)
-----------

``SIO_PERI_NONSEC`` stores ``0x33`` after an all-ones write. The datasheet
calls bit 4 reserved; the model stores it with no effect.

====================================== =============== ============ ===========
Reset                                  Cores reset     PERI_NONSEC  Spinlock 30
====================================== =============== ============ ===========
Core 1 SYSRESETREQ                     core 1          kept         kept
Core 0 SYSRESETREQ                     core 0          kept         kept
PSM FRCE_OFF.PROC1 for 50 ms           core 1          kept         kept
Watchdog, PSM WDSEL = PROC0 and PROC1  both            kept         kept
Watchdog, PSM WDSEL = SIO              both            cleared      released
====================================== =============== ============ ===========

PSM DONE reads ``0x1ffffff`` normally and ``0x0ffffff`` while PROC1 is held.

POWMAN writes from Non-secure code (A2)
---------------------------------------

A Non-secure privileged write by a CPU to POWMAN SCRATCH0 or BOOT3, at any of
the four atomic addresses, changes nothing and raises no fault. The datasheet
forbids the write but does not say what happens. ``a2`` follows the chip for
these two registers. ``a4-control`` faults. Other registers, unprivileged code
and DMA are unmeasured, and fault in both.

PLLs and crystal (A2)
---------------------

* Writing ``FBDIV = 0x64`` while a PLL is held in reset has no effect and
  raises no fault. FBDIV read 0 while held and after release, on both PLLs.
  The model drops every write to a held PLL.
* A PLL locks 48.6 to 51.6 us after power-up at REFDIV 1 and 12 MHz, at VCO
  frequencies of 1.2 and 1.5 GHz. The model uses 600 reference periods
  times REFDIV. That scaling is an assumption.
* The crystal reports STABLE 49 to 57 us after its startup counter would end,
  measured with a warm crystal. The model adds 600 crystal periods.

TRNG (A2)
---------

* RNG_VERSION reads ``0xf``. DEBUG_EN_INPUT reads 0 after an all-ones write.
* BUSY reads 3 while collecting.
* RST_BITS_COUNTER has no visible effect once a block is valid.
* While the TRNG is held in reset, reads of the interrupt registers return reset
  values, and a write to the mask register is dropped without a fault.
* At SAMPLE_CNT1 100 and 150 MHz, a block took at most 19,419 cycles with all
  checks bypassed, and 61,997 and 77,829 cycles with them on.
* At SAMPLE_CNT1 25 with the checks on, two attempts failed the autocorrelation
  test and never produced a block within 2 s.

:doc:`rp2350-trng` describes what the model does with these results.

RCP salts (A4)
--------------

Two runs on one A4 board read whether each core's RCP salt was still valid
after a reset:

===================================== ============= =============
Reset                                 Core 0 salt   Core 1 salt
===================================== ============= =============
Core 0 SYSRESETREQ                    cleared       cleared
Core 1 SYSRESETREQ                    kept          kept
PSM FRCE_OFF.PROC1 hold and release   kept          kept
===================================== ============= =============

``a4-control`` follows this table. Three limits apply:

* Core 1's result after the core 0 reset is conditional. Core 1 had been halted
  just after a ``WFE`` in the boot ROM's wait loop, and a fault before its next
  instruction is not excluded.
* Core 0's salt was not read before its own reset.
* The runs read whether a salt was valid, not its value.

A second write to a valid salt faults in the model, as the datasheet says
(section 3.6.3.1). Firmware that relaunches core 1 and sets its salt again
therefore takes an NMI on both cores. No traced run has observed that on a
chip.

No A2 chip was measured. ``a2`` keeps an older assumption: a core's own reset
clears that core's own salt. Watchdog resets are unmeasured on both steppings.

PIO instructions written to SMx_INSTR (A4)
------------------------------------------

One A4 chip ran a program in SRAM at a 48 MHz system clock. State machine 0 of
PIO0 stalled in ``irq wait 0 rel`` with one word in the OSR and three more in
the TX FIFO. The processor then wrote ``out null, 32`` to SM0_INSTR until FSTAT
showed an empty FIFO, as the Pico SDK's ``pio_sm_drain_tx_fifo()`` does:

================================== ================== ======================
Autopull, state machine            FSTAT after one    OSR after the loop
================================== ================== ======================
On, clock divider 1                empty at read 2    spent
On, clock divider 46.875           empty at read 2-7  spent
On, state machine disabled         never empty        spent
Off, with ``pull noblock`` instead empty at read 1    holds the last word
================================== ================== ======================

The FSTAT column comes from a separate test with one word in the FIFO.

The loop races the state machine's clock. If a state machine cycle falls
between the last useful OUT and the FSTAT read, the last word stays in the OSR.
At divider 46.875 the loop as written left no word in 8 starts at different
points of that clock. With 4, 16 and 64 NOPs before the read it left one in 1, 2
and 8 of 8.

So a forced OUT that empties the OSR does not refill it. The state machine's
own next cycle does, even while its program stalls. A forced OUT that finds the
OSR empty takes a word from the FIFO and completes, even on a disabled state
machine. The model follows this for both steppings; no A2 chip was measured.

With a wait of several thousand cycles before each FSTAT read, the OSR held the
last word if the machine was enabled.

SM0_ADDR read 2 while the ``irq wait`` at address 1 stalled. The model reads 1.
Other stalled instructions were not measured.

A second run gave the same report. It used the same clock phases, so it adds no
independent samples.
