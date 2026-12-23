.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 SPI
==========

SPI0 is at ``0x40080000`` (IRQ 31) and SPI1 at ``0x40088000`` (IRQ 32). They
follow RP2350 datasheet section 12.3 and drive the serial pins edge by edge.

* Motorola and TI formats as master or slave, and Microwire as master only,
  with 4 to 16 bits
* Eight-entry FIFOs. A full receive FIFO drops data and sets the overrun flag;
  it does not stop transmission.
* Loopback, all interrupts and the 32-bit-period receive timeout
* Bus access and reset follow ACCESSCTRL. Non-secure code cannot see or change
  the reset bit of an SPI assigned to Secure code.

Limits:

* DMA requests from SPI are not connected.
* The per-SPI clock gates in CLOCKS have no effect.
* Writes to CR0, CR1 and CPSR during a transfer are ignored, and logged with
  ``-d unimp``. A ``clk_peri`` change rescales the transfer in progress.
* Route pins before enabling the SPI. Moving pins during a transfer is not
  supported.
* A pin function with no input pin reads 0.

With ``quick-mode=on`` transfers take no virtual time, in steps of at most 512
half-clocks before 1 ns must pass. The receive timeout keeps its length.
