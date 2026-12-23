# OV5640 register model: sources and choices

The model covers the register bytes that a small capture driver uses. It is not a sensor
model: it makes no pixels and measures no clock.

## Files

- `register-defaults.tsv` lists 171 register bytes with their reset value, access and the
  datasheet table, page and row. The source is the OV5640 datasheet v2.03 (2011-05-26):
  <https://cdn-learn.adafruit.com/assets/assets/000/118/994/original/OV5640_datasheet.pdf>
- `export-defaults.py` turns that list into `hw/i2c/rp2350-ov5640-defaults.inc`.
- `init.inc` is the register sequence of an MIT-licensed driver, used as test input.
  `LICENSE` holds its licence.

```sh
python3 tests/qtest/rp2350-camera/export-defaults.py | cmp - hw/i2c/rp2350-ov5640-defaults.inc
```

Of the 171 bytes, 147 have a reset value in the datasheet. The other 24 have none: 19
appear only inside an address range, and 5 (3634, 370C, 4514, 4520, 3824) have no row of
their own. The model refuses to read those until firmware writes them.

## From the datasheet

- Registers 300A and 300B read `56` and `40`. Register 3008 resets to `02`; bit 7 starts a
  software reset and bit 6 powers down.
- The clock must run for 1 ms before register access (pages 2-10 to 2-12).
- A software reset settles in less than 1 ms (table 8-4). The model uses 1 ms.
- Power-down keeps the registers (section 2.9).

## Choices the datasheet does not settle

- The address is not acknowledged while the sensor is powered down, unclocked or in reset.
- Unsupported registers, and writes to the ID, are not acknowledged. If a long read runs
  into an unsupported register, that byte reads `FF`.
- The register pointer survives a STOP. Each write replaces it.
- A software reset restores the whole map at once, and 3008 then reads `02`.
- Reserved bits keep what was written.

One board's camera module may carry an OV5610. The model always identifies as an OV5640.
