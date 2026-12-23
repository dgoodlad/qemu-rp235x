.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 flash: XIP cache, QMI and the read-only flash
====================================================

The default path
----------------

The CPUs read and run cached flash addresses (``0x10000000`` to ``0x11ffffff``)
from a mapped copy of the image. This is fast, and skips the cache and the
serial bus. Address translation, ACCESSCTRL, SAU and MPU still apply.

A CPU falls back to the modelled cache and QMI when the mapping cannot be
exact: without ``-icount``, without the ``w25q32rv-jq-ro`` flash, with the cache
disabled or lines pinned in this window, or while QMI is in direct mode. DMA
and the uncached windows always use the modelled path.

Two effects are lost on the default path:

* Cache counters, cache contents and serial traffic do not reflect CPU reads.
* A cached byte never outlives a change of mapping, as it could on a chip.

``-M rp2350,xip-checked=on`` sends every access through the modelled cache and
QMI. Use it to study the cache, the counters, streaming or flash commands.

Changing the QMI mapping, XIP control, clock, reset or permissions updates the
mapping for both cores before the next access.

XIP cache
---------

16 KiB, two ways, 8-byte lines. The model covers misses through QMI, separate
Secure and Non-secure ways, invalidation, pinning (cache as SRAM), the
hit and access counters, and read-only streaming. Replacement is random.
Nothing writes back, because flash is read-only.

QMI
---

* The eight address translation registers and both chip selects
* Serial, dual and quad reads, with the commands ``03``, ``0b``, ``3b``, ``6b``,
  ``bb`` and ``eb``
* Direct mode with its FIFOs, for 8- and 16-bit frames of any width
* Burst rules: cooldown, page breaks and MAX_SELECT

Memory writes, DTR, continuous-read mode, and read delay are not supported. Setup
and hold times are stored and have no effect. Reads take no CPU time.

Flash
-----

``w25q32rv-jq-ro`` models the read side of a Winbond W25Q32RV-JQ. It follows
revision F of the datasheet and needs a 4 MiB image:

.. code-block:: bash

  -drive if=none,id=flash,format=raw,readonly=on,file=flash.bin \
  -device w25q32rv-jq-ro,bus=qmi0,drive=flash

``bus=qmi1`` selects the second chip select. The device supports the read
commands above, JEDEC ID, the two status registers, entering and leaving QPI,
and software reset. It has no program, erase, SFDP or security registers.
Any other command stops QEMU with an error, so firmware never sees a false
success.

QEMU reads the image once at start-up and never changes the file.
