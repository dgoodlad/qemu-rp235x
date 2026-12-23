# CST816D and QMI8658C models: sources and choices

Both models cover the registers that board firmware uses at start-up and for touch input.

## Sources

- Hynitron CST816D datasheet V1.3, sections 7.1, 7.2 and 7.4 to 7.6:
  <https://files.waveshare.com/wiki/common/CST816D_datasheet_En_V1.3.pdf>
- Waveshare's example code for the RP2350-Touch-LCD-2, for register addresses 01 to 06:
  <https://files.waveshare.com/wiki/RP2350-Touch-LCD-2/RP2350-Touch-LCD-2.zip>
- QST QMI8658C datasheet 0.9, sections 5.2 to 5.4, 5.8, 7 and 12.2:
  <https://qstcorp.com/upload/pdf/202202/QMI8658C%20datasheet%20rev%200.9.pdf>

## CST816D

From the sources: address 15, active-low reset with 100 ms to restart, A7 = `B6`, FE = 01
disables sleep, FA = 41, 11 or 71 selects point, gesture or all interrupts, and the high
coordinate bytes use four bits.

Choices:

- Event codes in bits 7:6 of byte 03: 0 down, 1 up, 2 contact. The finger count is 1
  except on "up".
- FA bit 6 enables down and up, bit 5 contact with changed coordinates, bit 4 gestures.
- The interrupt is low for 1 ms. A new event restarts the pulse.
- A read returns the report as it was when the read started.
- The pointer survives a STOP and wraps at FF.
- Unsupported registers are not acknowledged. If a long read runs into one, that byte
  reads `FF`.

Test vectors, as [gesture, fingers, XH, XL, YH, YL]:

| Input | Bytes |
| --- | --- |
| Down, x = ABC, y = 123, gesture 05 | 05 01 0A BC 01 23 |
| Contact, x = 135, y = FED, gesture 00 | 00 01 81 35 0F ED |
| Up, x = 246, y = 789, gesture 0B | 0B 00 42 46 07 89 |

## QMI8658C

From the datasheet: reset values 00 = 05, 02 = 20, 03 = 00, 04 = 00 and 08 = 00; writable
bits `E1` in register 02 and `DB` in register 08; writing `B0` to register 60 resets the
part. The address is 6B, or 6A with SA0 high or open.

The datasheet gives two ways to advance the register address during a long read: bit 6 of
register 02, and bit 7 of the address byte. It does not say how they combine. The model
advances if either is set.

A reset completes at once. Sensor data, the FIFO and the revision register are absent.
