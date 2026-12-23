#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Actual two-core Secure/NS transactions, observed through QTest (no ROM run)."""
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time

from run import HERE, qmp_command, require, sha


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--rom', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--execution-profile', choices=['accurate', 'quick-functional'],
                        help='Require this profile from the actual guest process')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sio-peri-') as temp:
        path = Path(temp)
        guest = path / 'guest.elf'
        subprocess.run([
            'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
            '-nostdlib', f'-Wl,-T,{HERE / "dma-cpu-ns.ld"}',
            str(HERE / 'sio-peri-nonsec.S'), '-o', str(guest)], check=True)
        with (path / 'qemu.log').open('w+') as log:
            process = subprocess.Popen([
                str(args.qemu.resolve()), '-M', 'rp2350',
                '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                '-display', 'none', '-serial', 'none', '-monitor', 'none',
                '-kernel', str(guest), '-bios', str(args.rom.resolve()),
                '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
                '-qtest-log', '/dev/null', '-qmp',
                f'unix:{path / "qmp"},server=on,wait=off'], stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 10
                while not (path / 'qtest').exists():
                    require(process.poll() is None and time.monotonic() < deadline,
                            'QEMU startup')
                    time.sleep(0.01)
                with socket.socket(socket.AF_UNIX) as qt, \
                        socket.socket(socket.AF_UNIX) as qm:
                    qt.settimeout(3)
                    qm.settimeout(3)
                    qt.connect(str(path / 'qtest'))
                    qm.connect(str(path / 'qmp'))
                    with qt.makefile('rwb', buffering=0) as stream, \
                            qm.makefile('rwb', buffering=0) as qmp:
                        json.loads(qmp.readline())
                        qmp_command(qmp, 'qmp_capabilities')
                        profile = None
                        if args.execution_profile is not None:
                            profile = qmp_command(qmp, 'qom-get',
                                {'path': '/machine', 'property': 'execution-profile'})
                            quick = qmp_command(qmp, 'qom-get',
                                {'path': '/machine', 'property': 'quick-mode'})
                            require(profile == args.execution_profile and
                                    quick == (profile == 'quick-functional'),
                                    f'guest execution profile: {profile}, quick={quick}')

                        def command(text):
                            stream.write((text + '\n').encode())
                            reply = stream.readline().decode().strip()
                            require(reply.startswith('OK'), reply)
                            return reply

                        def read(address):
                            return int(command(f'readl {address:#x}').split()[1], 16)

                        def write(address, value):
                            command(f'writel {address:#x} {value:#x}')

                        def wait_for(predicate):
                            limit = time.monotonic() + 5
                            while not predicate():
                                require(process.poll() is None and
                                        time.monotonic() < limit, 'guest progress')
                                time.sleep(0.01)

                        def policies(expected):
                            require(read(0xd0000190) == expected[0], 'live core0 policy')
                            peer = qmp_command(qmp, 'human-monitor-command',
                                {'command-line': 'xp /1wx 0xd0000190', 'cpu-index': 1})
                            require(f': 0x{expected[1]:08x}' in peer, 'live core1 policy')

                        bases = [0x20001000, 0x20001400]
                        wait_for(lambda: all(read(b + 28) == 1 for b in bases))
                        snapshots = [[read(b + 4 * n) for n in range(7)]
                                     for b in bases]
                        # A2 measurement: all-ones stores 0x33, so the
                        # guest's ~0x23|pattern write keeps bit4 too.
                        require(snapshots == [[1, 0, 0x31, 14, 0, 0x31, 1],
                                              [1, 0, 0x12, 14, 0, 0x12, 1]],
                                f'per-core policy/reset/mask/progress: {snapshots}')
                        targets = [0xd0020190] * 2 + [0xd0000080] * 2 + \
                                  [0xd0000200] * 2 + [0xd0000190] * 2 + \
                                  [0xd0020190] * 2 + [0xd0000080] * 2 + \
                                  [0xd0000200] * 2
                        faults = [[read(b + 0x40 + n * 12 + k * 4)
                                   for n in range(14) for k in range(3)]
                                  for b in bases]
                        expected = [v for addr in targets for v in (0x8200, addr, 3)]
                        require(faults == [expected, expected],
                                f'actual Secure/NS bus faults: {faults}')
                        # Processor-only resets must not reset SIO, including
                        # the selected core's own policy or the peer's policy.
                        require(read(0xd0000178) == 1 << 30, 'claim spinlock30')

                        def lock_held():
                            require(read(0xd000005c) == 1 << 30, 'spinlock30 retained')

                        for core in (0, 1):
                            write(bases[core] + 0x1f0, 1)
                            wait_for(lambda: read(bases[core] + 28) == 2)
                            require([read(b + 20) for b in bases] == [0x31, 0x12],
                                    'SYSRESETREQ retained policies')
                            policies([0x31, 0x12])
                            lock_held()
                        write(0x40018004, 1 << 24)
                        write(0x40018004, 0)
                        wait_for(lambda: read(bases[1] + 28) == 3)
                        policies([0x31, 0x12])
                        lock_held()
                        for core in (0, 1):
                            write(0x40018008, 1 << (23 + core))
                            # Directly exercise the PSM watchdog input, without
                            # claiming watchdog counter timing coverage.
                            qmp_command(qmp, 'stop')
                            command('set_irq_in /machine/psm watchdog 0 1')
                            command('set_irq_in /machine/psm watchdog 0 0')
                            qmp_command(qmp, 'cont')
                            wait_for(lambda: read(bases[core] + 28) == (3 if core == 0 else 4))
                            policies([0x31, 0x12])
                            lock_held()
                        require([read(b + 20) for b in bases] == [0x31, 0x12],
                                'PROC1 hold/watchdog retained policies')
                        # A2 measurement: SIO-only WDSEL resets SIO
                        # (PERI_NONSEC, spinlocks) and both processors.
                        write(0x40018008, 1 << 21)
                        qmp_command(qmp, 'stop')
                        command('set_irq_in /machine/psm watchdog 0 1')
                        command('set_irq_in /machine/psm watchdog 0 0')
                        qmp_command(qmp, 'cont')
                        wait_for(lambda: [read(b + 28) for b in bases] == [4, 5])
                        require([read(b + 20) for b in bases] == [0, 0],
                                'SIO-stage reset cleared policies before reboot')
                        policies([0, 0])
                        require(read(0xd000005c) == 0, 'SIO-stage reset released spinlocks')
                        qmp_command(qmp, 'stop')
                        qmp_command(qmp, 'system_reset')
                        policies([0, 0])
                result = {'status': 'passed', 'qemu_sha256': sha(args.qemu),
                          'rom_sha256': sha(args.rom), 'guest_sha256': sha(guest),
                          'requested_execution_profile': args.execution_profile,
                          'model_execution_profile': profile,
                          'initial_cores': snapshots, 'faults': faults,
                          'reset_paths': ['SYSRESETREQ0', 'SYSRESETREQ1',
                                          'PROC1 hold', 'PSM watchdog0',
                                          'PSM watchdog1', 'PSM watchdog SIO',
                                          'machine reset']}
            finally:
                process.terminate()
                process.wait(timeout=5)
            require(process.returncode in (0, -15), 'QEMU exit')
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS two-core policy, 28 actual bus faults and seven reset paths')


if __name__ == '__main__':
    main()
