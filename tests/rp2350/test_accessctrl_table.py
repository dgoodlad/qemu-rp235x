#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Complete ACCESSCTRL policy table, CPU caller rules and atomic aliases."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from run import HERE, qmp_command, require, sha
from test_scr_storage import target

# Literal oracle from release8 table944 and tables950..1003, not model data.
RESETS = [
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xb8, 0xb8, 0xff, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xb8,
    0xb8, 0xf8, 0xb8, 0xb8, 0xb8, 0xb8, 0xb8, 0xb8,
    0xb8, 0xb8, 0xb8, 0xb8, 0xb8, 0xf8,
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--rom', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='accessctrl-') as temp:
        root = Path(temp)
        guest = root / 'guest.elf'
        subprocess.run([
            'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
            '-ffreestanding', '-fno-builtin', '-Os', '-nostdlib',
            f'-Wl,-T,{HERE / "dma-cpu-ns.ld"}',
            str(HERE / 'accessctrl-table.S'), str(HERE / 'accessctrl-table.c'),
            '-o', str(guest)], check=True)
        with target(args.qemu, root, 'rp2350,silicon-profile=a2', [
                '-kernel', str(guest), '-bios', str(args.rom.resolve()),
                '-icount', 'shift=0,sleep=off']) as (command, qmp):
            def read(a):
                return int(command(f'readl {a:#x}').split()[1], 16)

            def write(a, v):
                command(f'writel {a:#x} {v:#x}')

            limit = time.monotonic() + 10
            while not read(0x20001000):
                require(time.monotonic() < limit, 'CPU completion')
                time.sleep(.01)
            observed = [read(0x20001000 + 4 * i) for i in range(4)]
            require(observed == [0xacc354, 54, 164, 59], f'CPU table/callers: {observed}')
            qmp_command(qmp, 'stop')
            # Debugger remains unlocked after core0 locks itself.
            write(0x40060058, 0xacce0079)
            require(read(0x40060058) == 0x79, 'per-master LOCK')
            # Exercise actual core1 Secure instructions, including revocation
            # of a warmed SRAM page and forwarding NS to peripheral filters.
            write(0x20081000, 0x5a3196e7)
            peer_observations = []
            for n, force, faults, policy in (
                    (1, 0, 0, 0x5b), (2, 2, 3, 0xb8),
                    (3, 2, 0, 0xb8), (4, 0, 0, 0x5b), (5, 0, 0, 0xb8)):
                write(0x40060040, 0xacce00ff if n == 3 else 0xacce00b8)
                write(0x400600b0, 0xacce00ff if n == 3 else 0xacce00b8)
                write(0x401000b0, 0)
                if n == 5:
                    write(0x40060000, 0xacce0002)  # Core1-only LOCK.
                write(0x40060004, 0xacce0000 | force)
                write(0x40060058, 0xacce00b8)
                write(0x2000200c, faults)
                write(0x20002000, n)
                qmp_command(qmp, 'cont')
                limit = time.monotonic() + 5
                while read(0x20002004) != n:
                    require(read(0x20002000) != 0xbad and
                            time.monotonic() < limit, 'core1 probe completion')
                    time.sleep(.01)
                qmp_command(qmp, 'stop')
                values = [read(0x20002000 + 4 * i) for i in range(2, 9)]
                require(values == [2 if faults else 0, faults,
                        0x39a7c561 if faults else 0x5a3196e7,
                        0x39a7c561 if faults else 0, policy, force, 0],
                        f'FORCE_CORE_NS core1: {values}')
                require(read(0x401000b0) == (0 if force else 0x2c931af7),
                        'forward NS to internal POWMAN write filter')
                peer_observations.append(values)
            for i in range(54):
                write(0x40060014 + 4 * i, 0xacce0073)
            write(0x40060004, 0xacce0002)
            write(0x4006000c, 0xffffffff)
            write(0x40060010, 0xffffffff)
            qmp_command(qmp, 'system_reset')
            require(read(0x40060000) == 4 and read(0x40060004) == 0 and
                    read(0x4006000c) == read(0x40060010) == 0,
                    'full reset clears LOCK/FORCE')
            for i, reset in enumerate(RESETS):
                a = 0x40060014 + 4 * i
                require(read(a) == reset, f'reset {a:#x}')
                write(a, 0xacceff55)
                write(a + 0x2000, 0xacce00a0)
                require(read(a) == 0xf5, f'SET {a:#x}')
                write(a + 0x3000, 0xacce0050)
                require(read(a + 0x1000) == 0xa5, f'CLR/read alias {a:#x}')
                write(a + 0x1000, 0xacce003c)
                require(read(a) == 0x99, f'XOR {a:#x}')
                write(a + 0x2000, 0x66)  # Invalid password is not transformed.
                require(read(a) == 0x99, f'bad alias password {a:#x}')
                write(a, 0xacce0000 | reset)
            for i in range(54):
                write(0x40060014 + 4 * i, 0xacce0027)
            write(0x4006000c, 0xffffffff)
            write(0x40060010, 0xffffffff)
            write(0x40060004, 0xacce0002)
            write(0x40060000, 0xacce0001)
            write(0x40060008, 0xacce0001)
            require(read(0x40060000) == 5 and read(0x40060004) == 2,
                    'CFGRESET preserves FORCE and LOCK')
            require([read(0x40060014 + 4 * i) for i in range(54)] == RESETS and
                    read(0x4006000c) == read(0x40060010) == 0,
                    'CFGRESET restores every policy word and GPIO mask')
            write(0x40060000, 0xacce0008)
            write(0x40060008, 0xacce0001)
            write(0x40060004, 0xacce0000)
            require(read(0x40060000) == 13 and read(0x40060004) == 2,
                    'debugger LOCK')
        args.output.write_text(json.dumps(dict(status='passed',
            qemu_sha256=sha(args.qemu), guest_sha256=sha(guest),
            cpu=observed, peer=peer_observations,
            policy_words=54, dma_write_denials=observed[3],
            atomic_aliases=True), indent=2) + '\n')
        print('PASS 54 policy words, 166 CPU faults, 59 DMA write denials, '
              'caller/LOCK/reset/alias/FORCE rules')


if __name__ == '__main__':
    main()
