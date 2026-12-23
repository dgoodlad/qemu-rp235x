.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 ACCESSCTRL
=================

ACCESSCTRL decides which bus master, security state and privilege level may
reach each peripheral. The model checks it on every CPU and DMA access. The
register contract is RP2350 datasheet section 10.6 and tables 944 to 1003.

Access rules
------------

* Any master may read every register, DMA included.
* Unprivileged writes and DMA writes raise a bus error.
* Every write except to GPIO_NSMASK0/1 needs ``0xacce`` in bits 31:16. A wrong
  password raises a bus error, even after LOCK.
* Non-secure privileged writes are ignored, with one exception. They may set or
  clear bit 0 (NSU) of a policy word whose bit 1 (NSP) is already set.
* A LOCK bit makes writes from its master silently ineffective. LOCK bits can
  only be set. LOCK.DMA always reads 1.
* The XOR, SET and CLR addresses (+0x1000, +0x2000, +0x3000) share storage with
  the plain address, and read as it does.
* Undefined offsets raise a bus error.

Controls, relative to ``0x40060000``:

====== ============== ============== ============
Offset Name           Writable       Reset
====== ============== ============== ============
0x00   LOCK           ``0x0000000b`` ``0x4``
0x04   FORCE_CORE_NS  ``0x00000002`` 0
0x08   CFGRESET       ``0x00000001`` 0
0x0c   GPIO_NSMASK0   ``0xffffffff`` 0
0x10   GPIO_NSMASK1   ``0xff00ffff`` 0
====== ============== ============== ============

The 54 policy words follow at 0x14. Bits 0 to 3 grant NSU, NSP, SU and SP
access; bits 4 to 7 grant core 0, core 1, DMA and the debugger. SU also needs
SP, and NSU also needs NSP. A word whose peripheral is not modelled is storage
only; the peripheral's address still raises a bus error.

FORCE_CORE_NS makes core 1's bus accesses Non-secure without changing the
core's own state. SIO accesses stay local to the core and keep their security.

Model choices
-------------

* A policy change takes effect before the next access. The model drops cached
  translations for both cores when a policy changes.
* Accesses from QEMU's gdbstub, monitor and qtest count as the debugger master in
  Secure state. They do not show what firmware may do.

``tests/rp2350/test_accessctrl_table.py`` checks every reset value, mask and
fault from real code on both cores, and denied writes from real DMA transfers.
