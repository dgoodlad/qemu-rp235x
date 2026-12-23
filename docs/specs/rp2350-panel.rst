.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 board panels
===================

A panel device watches the GPIO pads and decodes the serial signal into the
display's memory. It has no window and no shortcut for writing pixels, so what
it shows is what the firmware sent.

Devices
-------

=============================== =========================== =======================
Device                          Panel                       Pins (GPIO)
=============================== =========================== =======================
``rp2350-panel-receiver``       ST7789T3, 240x320,          clock 18, data 19,
                                touch-lcd-2                 D/C 16, CS 17,
                                                            reset 20, backlight 15
``rp2350-pio-panel-receiver``   ST7796S, 320x480,           clock 18, data 19,
                                touch-lcd-3-5               D/C 20, CS 21,
                                                            reset 23, backlight 22
=============================== =========================== =======================

Both need ``pads=/machine/pads0``. The 2-inch device expects SPI0. The 3.5-inch
device accepts SPI0 or PIO0 on the clock and data pins, and its ``columns``,
``rows`` and ``mirror-x`` options adapt it to a similar panel. ``mirror-x`` is
on by default because this panel scans its columns in reverse; frames then use
the touch controller's coordinates.

Both share one decoder. It supports four-wire serial input and RGB565 pixels,
windows, and MADCTL's MX, MY and BGR bits. Gamma, panel timing and vendor
commands are ignored.

While MADCTL has MV, ML or MH set, or the pixel format is not RGB565, the
decoder drops every pixel. ``errors`` stays zero, and ``-d unimp`` logs the
command that caused it.

Reading the panel
-----------------

Properties at ``/machine/peripheral/<id>``:

``gram-rgb565be``
  The display memory, row by row, four hex digits per pixel. Pixels never
  written have no meaning.

``receipt``
  One line of counters and state, including whether the backlight is on and
  whether the panel is awake.

``errors``
  Zero while every observation was valid.

The firmware must reset the panel by its reset pin before a frame can be read.
A missing clock, data or D/C signal during a selected transfer sets ``errors``,
and later frame reads fail. Restart QEMU to recover.

Speed of the 2-inch panel
-------------------------

When nothing else can see the serial pins, the 2-inch device takes whole bytes
from SPI0 at the time each byte would have ended. FIFO levels, interrupts and
status bits keep their timing. Anything that could notice the difference, such
as a PIO program reading a pin or a pin interrupt, switches back to single
edges. ``edge-level=on`` forces single edges.

Speed of the 3.5-inch panel
---------------------------

With ``fast-mode=on``, QEMU recognises a PIO0 program that shifts bytes out on
the clock and data pins and runs it in batches. Other observers of those pins,
or a program it does not recognise, keep the slow path.
