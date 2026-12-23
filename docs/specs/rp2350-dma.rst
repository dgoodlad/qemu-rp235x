.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 DMA
==========

The controller has 16 channels at ``0x50000000``, following RP2350 datasheet
section 12.6.

What works
----------

* Byte, halfword and word transfers with fixed, increasing, decreasing and
  double-step addresses, address rings and byte swap
* All four register orders and their trigger registers, MULTI_CHAN_TRIGGER,
  chaining, null triggers and quiet interrupts
* Four interrupt groups, wired to both cores
* The four pacing timers, permanent requests, and requests from PIO
* Channel security, its automatic lock, the eight-region DMA MPU and hiding of
  MPU addresses from Non-secure code
* Abort, and error halt with write-one-to-clear flags

Every transfer goes through ACCESSCTRL with the channel's own security and
privilege. A denied read suppresses the paired write. Requests from SPI, I2C,
PWM and other peripherals are not connected.

The model has no transfer pipeline. It stops exactly between two transfers
when permissions change; a chip may have more in flight.

Resetting DMA or PIO alone while a PIO request is outstanding is not supported
and blocks that request. A chip-level reset clears both ends.

Limits that fault
-----------------

The model refuses what it does not support with a bus fault:

* setting EN on a channel that a PIO request paces, unless the transfer size is
  a word
* setting EN together with HIGH_PRIORITY or SNIFF_EN, or with a request from a
  peripheral that is not connected
* a non-zero SNIFF_CTRL, or opening the sniffer to lower security levels
* a non-zero mode field in TRANS_COUNT
* writing the addresses of a busy channel, or changing any of its CTRL bits
  except EN and the error flags
* a pacing timer with a dividend but a divisor of 0
* the XOR, SET and CLR aliases of the trigger registers, INTR, INTS,
  MULTI_CHAN_TRIGGER and CHAN_ABORT

Request reassignment
--------------------

The datasheet does not say what happens to outstanding requests when a channel's
TREQ_SEL changes. By default the model refuses the change with a bus fault. With ``-global
rp2350-dma.rebind-clears-dreq=on``, a change on an idle channel clears its
counter, as a write to DBG_CTDREQ would. The read-only property
``rebind-clears`` counts how often that happened.

Timing
------

By default each transfer takes one system clock plus 1 ns. ``quick-mode=on``
runs up to 64 ready transfers at one point in virtual time, then waits at
least 1 ns. Requests still have to arrive, timers still pace, and permission
checks still happen for each transfer. The limit of 64 survives guest resets,
so no channel program can stop time.

Tracing
-------

The ``rp2350_dma_*`` trace events record each issue and completion.
