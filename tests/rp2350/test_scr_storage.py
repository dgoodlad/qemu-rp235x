#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""SCR storage/security contract with real Secure/NS CPU accesses and controls."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time

from run import HERE, qmp_command, require, sha


@contextmanager
def target(qemu, path, machine, extra):
    with (path / 'qemu.log').open('w+') as log:
        process = subprocess.Popen([
            str(qemu.resolve()), '-M', machine, '-accel', 'tcg,thread=single',
            '-display', 'none', '-serial', 'none', '-monitor', 'none',
            '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
            '-qtest-log', '/dev/null', '-qmp',
            f'unix:{path / "qmp"},server=on,wait=off', *extra], stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not (path / 'qtest').exists():
                require(process.poll() is None and time.monotonic() < deadline,
                        'QEMU startup')
                time.sleep(.01)
            with socket.socket(socket.AF_UNIX) as qt, socket.socket(socket.AF_UNIX) as qm:
                qt.settimeout(3)
                qm.settimeout(3)
                qt.connect(str(path / 'qtest'))
                qm.connect(str(path / 'qmp'))
                with qt.makefile('rwb', buffering=0) as stream, qm.makefile('rwb', buffering=0) as qmp:
                    json.loads(qmp.readline())
                    qmp_command(qmp, 'qmp_capabilities')

                    def command(text):
                        stream.write((text + '\n').encode())
                        reply = stream.readline().decode().strip()
                        require(reply.startswith('OK'), reply)
                        return reply

                    yield command, qmp
        finally:
            process.terminate()
            process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--rom', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='scr-storage-') as temp:
        root = Path(temp)
        guest = root / 'guest.elf'
        subprocess.run([
            'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
            '-nostdlib', f'-Wl,-T,{HERE / "dma-cpu-ns.ld"}',
            str(HERE / 'scr-storage.S'), '-o', str(guest)], check=True)
        native = root / 'native'
        native.mkdir()
        with target(args.qemu, native, 'rp2350', [
                '-kernel', str(guest), '-bios', str(args.rom.resolve()),
                '-icount', 'shift=0,sleep=off']) as (command, qmp):
            def read(address):
                return int(command(f'readl {address:#x}').split()[1], 16)

            deadline = time.monotonic() + 5
            while read(0x20001100) == 0:
                require(time.monotonic() < deadline, 'guest completion')
                time.sleep(.01)
            require(read(0x20001100) == 0x53435231, 'guest fault')
            # Arm DDI0553A.g D1.2.178 / M33 GUG Tables4-11/12:
            # DEEP shared, DEEPS Secure-only, SEVONPEND/SLEEPONEXIT banked.
            expected = [0, 0, 0x14, 4, 2, 0x10, 2, 0x14, 0x14,
                        0xe, 0x10, 0x10, 0xe, 0x10, 0, 0xe, 0,
                        4, 4, 0x16, 4, 0x16, 0x1e, 0x12,
                        0x12, 0x1e, 0x12, 0, 0x12, 0x1e, 0x12]
            observed = [read(0x20001000 + 4 * i) for i in range(len(expected))]
            require(observed == expected, f'Secure/NS SCR sequence: {observed}')
            qmp_command(qmp, 'stop')
            # Last CPU pair proves both banks/shared fields are nonzero.
            # Observe reset with actual CPU reads, not NS debugger aliases.
            qmp_command(qmp, 'system_reset')
            command('writel 0x20001100 0')
            qmp_command(qmp, 'cont')
            deadline = time.monotonic() + 5
            while read(0x20001100) == 0:
                require(time.monotonic() < deadline, 'reset guest completion')
                time.sleep(.01)
            require(read(0x20001100) == 0x53435231 and
                    read(0x20001000) == read(0x20001004) == 0,
                    'CPU-observed SCR reset')
        controls = {}
        for machine in ('mps2-an505', 'mps3-an547'):
            path = root / machine
            path.mkdir()
            with target(args.qemu, path, machine, ['-S']) as (command, qmp):
                command('writel 0xe000ed10 0x1e')
                value = int(command('readl 0xe000ed10').split()[1], 16)
                require(value == 0x12, f'{machine} legacy SCR changed: {value:#x}')
                controls[machine] = value
        args.output.write_text(json.dumps(dict(status='passed',
            qemu_sha256=sha(args.qemu), rom_sha256=sha(args.rom),
            guest_sha256=sha(guest), observed=observed, expected=expected,
            reset_zero=True, unchanged_machine_controls=controls), indent=2) + '\n')
        print('PASS 31 actual Secure/NS SCR observations, reset and M33/M55 legacy controls')


if __name__ == '__main__':
    main()
