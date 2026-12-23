# qemu-rp235x

A QEMU fork that emulates the Raspberry Pi RP2350 microcontroller, the Pico 2 board and
two Waveshare touch-screen boards. It is based on QEMU 11.0.5.

It runs the unmodified RP2350 boot ROM, both Arm Cortex-M33 cores and flash images,
with the chip's security checks on every memory access. You can read the
display, inject touches and feed the camera from a script.

> [!IMPORTANT]
> **Many Pico programs do not run yet.** The Pico SDK's `hello_serial` and `blink_simple`
> run unmodified. There is no USB, ADC, second UART, double-precision coprocessor or RISC-V
> core. See [what is missing](../docs/system/arm/rp2350.rst#missing-devices-and-limits).

This is an independent project. It is not part of QEMU, and Raspberry Pi and Waveshare
have no part in it. Please do not report its bugs to QEMU.

The RP2350 code was written with the help of AI tools.

## What works

| Area | Support |
| --- | --- |
| CPU | Two Cortex-M33 cores, TrustZone, MPU, RCP and GPIO coprocessors |
| Memory | Boot ROM, SRAM, read-only flash through the XIP cache and QMI |
| Security | ACCESSCTRL and DMA permissions, GPIO masks, synthetic OTP for secure boot |
| Peripherals | PIO, DMA, UART0, SPI, I2C, PWM, TIMER0, TRNG, SHA-256, watchdog, clocks, GPIO |
| Displays | ST7789T3 (240x320) and ST7796S (320x480) |
| Touch | CST816D and FT6336U |
| Other parts | OV5640 camera control with synthetic images; register storage for the QMI8658C, ES8311 and AXP2101 |

Timing is not cycle-accurate. Do not use it to measure firmware speed.

## Build

On Ubuntu 24.04 or Debian:

```sh
sudo apt-get install build-essential ninja-build pkg-config python3-venv \
  libglib2.0-dev libpixman-1-dev libfdt-dev
python3 -B tests/rp2350/check.py --build
build/rp2350-release/qemu-system-arm -M help | grep rp2350
```

## Run

You need a boot ROM and a 4 MiB flash image. Raspberry Pi publishes the ROM as
`bootrom-combined.bin` in its
[pico-bootrom-rp2350 releases](https://github.com/raspberrypi/pico-bootrom-rp2350/releases).
Take the one from release A4, which matches the machines' default chip version.

```sh
build/rp2350-release/qemu-system-arm -M rp2350-touch-lcd-2,qspi-inputs=2 \
  -accel tcg,thread=single -icount shift=3,sleep=off \
  -bios bootrom-combined.bin -global rp2350-otp.synthetic-fixture=on \
  -drive if=none,id=flash,format=raw,readonly=on,file=flash.bin \
  -device w25q32rv-jq-ro,bus=qmi0,drive=flash \
  -display none -monitor stdio
```

Without a valid image in flash, the ROM tries USB boot and QEMU stops with `Lockup`.

The [machine guide](../docs/system/arm/rp2350.rst) explains the options, displays and
touch input.

## Test

```sh
python3 -B tests/rp2350/check.py
```

This takes about 10 minutes and needs no hardware. It needs a full clone, not a shallow one. See the [test guide](../tests/rp2350/README.md).

## Documentation

- [Machine guide](../docs/system/arm/rp2350.rst): boards, options, limits
- Device notes: [PIO](../docs/specs/rp2350-pio.rst), [DMA](../docs/specs/rp2350-dma.rst),
  [GPIO](../docs/specs/rp2350-gpio.rst), [SPI](../docs/specs/rp2350-spi.rst),
  [I2C](../docs/specs/rp2350-i2c.rst), [PWM](../docs/specs/rp2350-pwm.rst),
  [TRNG](../docs/specs/rp2350-trng.rst), [SYSCFG](../docs/specs/rp2350-syscfg.rst),
  [ACCESSCTRL](../docs/specs/rp2350-accessctrl.rst), [flash](../docs/specs/rp2350-xip.rst),
  [panels](../docs/specs/rp2350-panel.rst), [camera](../docs/specs/rp2350-camera.rst)
- [Measurements](../docs/specs/rp2350-measurements.rst) from real chips
- [QEMU's own README](../README.rst)

## Licence

QEMU as a whole is under the GNU GPL, version 2; see [LICENSE](../LICENSE). New files here are
GPL-2.0-or-later, except where a file says otherwise. The ST7789T3 decoder and
two camera test files contain MIT-licensed code, with its notices.
