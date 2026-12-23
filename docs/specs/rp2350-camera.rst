.. SPDX-License-Identifier: GPL-2.0-or-later

RP2350 synthetic camera
=======================

The boards' camera has two halves: a register model of the OV5640, always
present, and an optional image source that drives the parallel camera pins.
Neither models a lens, an image processor or the sensor's PLL.

Sensor registers
----------------

The OV5640 answers at I2C address ``0x3c`` when its power-down pin is low and
its clock has been valid for 1 ms. "Valid" means that PWM drives GPIO11 with a
running, changing output. The model does not measure the frequency.

The model supports 171 register bytes that common start-up sequences use. It
stores what firmware writes. Bytes whose reset value the datasheet omits
cannot be read before they are written. Other addresses are not
acknowledged. Standby keeps the registers; a software reset restores them and
keeps the sensor busy for 1 ms.

Image source
------------

``camera-dvp-source=pattern``
  A built-in test pattern that changes with each frame. Pixel (x, y) of frame n
  is ``(37*x + 17*y + x*y/8 + 29*n + 3) mod 256``.

``camera-dvp-source=raw,camera-dvp-file=PATH``
  One frame from a file, repeated. The file holds width times height bytes,
  one byte per pixel, row by row, without a header.

The source drives data on GPIO0 to 7, VSYNC on GPIO8, HREF on GPIO9 and the
pixel clock on GPIO10. It never touches guest memory: firmware must capture
the frame through PIO.

It sends frames only while the sensor is streaming, powered and clocked, and
its registers select 8-bit grey (0x4300 = 0x10, 0x501F = 0). Width and height
come from registers 0x3808 to 0x380B, up to 2592 by 1944. Another format, or a
file of the wrong size, leaves the pins low.

``camera-dvp-pclk-hz`` sets the pixel clock, 1 Hz to 15 MHz, default 15 MHz.
Frames start at least 33.3 ms apart. The sensor's own clock settings do not
change these times.

Changing the image while running
--------------------------------

With the raw source, write a file path to ``next-frame-file``:

.. code-block:: json

  {"execute": "qom-set", "arguments": {
    "path": "/machine/camera-dvp", "property": "next-frame-file",
    "value": "/path/next.y8"}}

QEMU reads the file at once and shows it from the next frame. The size must
match the current frame. Only one image can wait at a time. A system reset
drops a waiting image and keeps the current one.

Read-only properties at ``/machine/camera-dvp``:

* ``pending-generation``: number of the waiting image, or 0
* ``applied-generation``: number of the image shown, 0 for the start-up file
* ``active-sha256``: hash of the image shown
* ``frames``, ``pclk-rises``, ``timer-callbacks``: counters

For devices
-----------

``include/hw/i2c/rp2350-ov5640.h`` lets another device read the sensor's
settings and hear about changes. Callbacks may read state, not change it.
