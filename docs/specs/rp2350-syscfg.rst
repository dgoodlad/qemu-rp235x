.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 SYSCFG
=============

SYSCFG sits at ``0x40008000``. The contract is RP2350 datasheet section 12.15.2
and tables 1429 to 1435. The writable bits below are stored, and none has an effect.

====== ======================= ============== ==============
Offset Name                    Reset          Writable
====== ======================= ============== ==============
0x00   PROC_CONFIG             0              0
0x04   PROC_IN_SYNC_BYPASS     0              ``0xffffffff``
0x08   PROC_IN_SYNC_BYPASS_HI  0              ``0xff00ffff``
0x0c   DBGFORCE                ``0x6``        ``0xe``
0x10   MEMPOWERDOWN            0              ``0x1fff``
0x14   AUXCTRL                 0              ``0xff``
====== ======================= ============== ==============

* Bypassing a synchroniser does not change GPIO latency.
* DBGFORCE has no debug port behind it.
* MEMPOWERDOWN does not turn a memory off or change its contents.
* AUXCTRL's three documented effects, on POWMAN's clock before a watchdog reset,
  TRNG entropy and OTP supply detection, are not modelled.
* PROC_CONFIG's halt bits always read 0.

Reserved bits read 0, reads of the atomic addresses return the plain value, and
unknown offsets raise a bus error. While the block is in reset or its clock is
off, every access raises a bus error; a chip may behave differently.
