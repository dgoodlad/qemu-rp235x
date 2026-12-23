# RP2350 tests

Run every check from the top of the source tree:

```sh
python3 -B tests/rp2350/check.py
```

It builds QEMU in `build/rp2350-release`, then runs the QTests, the PIO tests, about 110
guest programs and the boot tests. It takes about 10 minutes and needs no hardware.
It needs a full clone, not a shallow one.
GitHub Actions runs the same command. `--build` only builds. `--sanitize` runs the
QTests with ASan and UBSan.

You need Linux on x86-64, QEMU's build dependencies, `curl`, `taskset`, `dpkg-deb` and:

```sh
rustup toolchain install 1.99.1 --profile minimal --target thumbv8m.main-none-eabihf
```

The script downloads two boot ROMs, one Pico SDK header and a Debian Arm compiler into
`build/rp2350`, and checks each against a fixed SHA-256. Do not edit the source tree
while it runs: several tests check that the tree and the binary stay the same.

## What the tests are

| Files | Purpose |
| --- | --- |
| `../qtest/rp2350-*-test.c` | Device tests without CPU code |
| `../functional/rp2350-*-test.py` | PIO and scheduling tests |
| `guest.c`, `*.S`, `dma-*.c` | Guest programs, numbered as cases 1 to 94 |
| `manifest*.json` | Expected results for each case, with the datasheet section behind them |
| `run.py` | Builds and runs guests, and checks their results |
| `test_*.py` | Tests with their own guest, often with wrong versions that must fail |
| `flash-*.S`, `flash-rust.rs` | Flash images that boot through the real ROM |
| `sdk/` | A Pico SDK program; build it yourself, see below |

Each guest reports into two 72-byte mailboxes, one per core, at `0x20001000` and
`0x20001100`. The words are: completion, core, case, guard, eight values, fault count,
exception, CFSR, SFSR, BFAR, guard. The expected words come from the datasheet, not from
the emulator. Do not update them to make a test pass.

To run one case, after `check.py` has fetched the tools:

```sh
export PATH="$PWD/build/rp2350/arm/usr/bin:$PATH"
python3 tests/rp2350/run.py build-guests
python3 tests/rp2350/run.py run-case --case 45 \
  --qemu build/rp2350-release/qemu-system-arm \
  --rom build/rp2350/manifest.bin --output /tmp/case45.json
```

## Known failures

Cases 18, 19, 22, 30 and 61 expect limits the model no longer has. `check.py` lists
each with its reason and accepts only that exact result. Newer versions of the same five
cases, in `manifest-a4-peripheral-r2.json`, must pass.

## Compiler version

Use GCC 12, as `check.py` does. The A2 manifests contain the addresses where each core
stops, and other compilers move them.

## Pico SDK program

`sdk/` checks that the SDK's start-up code runs: initialised data, zeroed BSS, a
constructor and the 150 MHz clock. It needs a Pico SDK checkout at the commit named in
`manifest.json`, CMake, Ninja, and an Arm compiler with newlib:

```sh
cmake -S tests/rp2350/sdk -B build/rp2350/sdk -G Ninja \
  -DPICO_SDK_PATH="$PICO_SDK_PATH" -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=Release
cmake --build build/rp2350/sdk
arm-none-eabi-objcopy -O binary --gap-fill=0xff --pad-to=0x10400000 \
  -j .text -j .rodata -j .binary_info -j .data -j .flash_end \
  build/rp2350/sdk/flash-sdk.elf build/rp2350/sdk/flash-sdk.bin
python3 tests/rp2350/run.py run-boot --sdk \
  --qemu build/rp2350-release/qemu-system-arm --rom build/rp2350/manifest.bin \
  --image build/rp2350/sdk/flash-sdk.bin --output build/rp2350/sdk/result.json
```

`run-boot` accepts only the image whose hash is in `manifest.json`, so another compiler
or SDK version is refused.

## When you merge a new QEMU version

`test_icount_repeat.py` and `rp2350-idle-clock-test.py` guard fixes to QEMU's instruction
counting that make two-core runs repeatable. Two more fixes have no test. After a merge,
check that `icount_start_warp_timer()` still returns early while a reset is pending and
while a CPU is stopping.
