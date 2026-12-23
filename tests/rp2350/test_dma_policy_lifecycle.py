#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only actual NS mixed bitmaps and live DMA MPU changes, no reset oracle."""
import argparse
import json
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time

import run as runner


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--unit', choices=('lifecycle', 'atomic'), default='lifecycle')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree, binary = runner.tree_id(), runner.sha(args.qemu)
    unit = 'dma-policy-lifecycle' if args.unit == 'lifecycle' else 'dma-atomic-storage'
    elf = args.output.resolve() / f'{unit}.elf'
    build = ['arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
             '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
             '-Wl,--section-start=.policy_vectors=0x20003000',
             '-Wl,--section-start=.policy_text=0x20004000',
             f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}',
             str(runner.HERE / 'dma-cpu-ns.S'),
             str(runner.HERE / f'{unit}.c'), '-o', str(elf)]
    subprocess.run(build, check=True)
    symbols = {v[2]: int(v[0], 16) for line in subprocess.check_output(
        ['arm-none-eabi-nm', str(elf)], text=True).splitlines()
        if len(v := line.split()) == 3}
    records = []
    for profile in ('a2', 'a4-control'):
        record = {'kind': f'host-only-{unit}', 'profile': profile,
                  'status': 'failed', 'build_command': build, 'provenance': {
                      'tree_sha256': tree, 'qemu_sha256': binary,
                      'elf_sha256': runner.sha(elf)}}
        records.append(record)
        logpath = args.output / f'{profile}.log'
        with tempfile.TemporaryDirectory(prefix='rp2350-dma-policy-') as temp, logpath.open('w+') as log:
            path = Path(temp)
            command = [str(args.qemu.resolve()), '-M', f'rp2350,silicon-profile={profile}',
                       '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                       '-display', 'none', '-serial', 'none', '-monitor', 'none',
                       '-kernel', str(elf),
                       '-qmp', f'unix:{path / "qmp"},server=on,wait=off',
                       '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
                       '-qtest-log', '/dev/null']
            record['command'] = command
            start = time.monotonic()
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = start + 10
                while not (path / 'qtest').exists():
                    runner.require(process.poll() is None and time.monotonic() < deadline,
                                   'DMA policy guest startup')
                    time.sleep(0.01)
                with socket.socket(socket.AF_UNIX) as client, socket.socket(socket.AF_UNIX) as qmp:
                    client.settimeout(1)
                    qmp.settimeout(1)
                    client.connect(str(path / 'qtest'))
                    qmp.connect(str(path / 'qmp'))
                    stream = client.makefile('rwb', buffering=0)
                    control = qmp.makefile('rwb', buffering=0)
                    json.loads(control.readline())
                    runner.qmp_command(control, 'qmp_capabilities')
                    while time.monotonic() < deadline:
                        words = []
                        for core in range(2):
                            stream.write(f'read {0x20002000 + core * 256:#x} 128\n'.encode())
                            reply = stream.readline().decode().strip()
                            runner.require(reply.startswith('OK 0x'), reply)
                            words.append(list(struct.unpack('<32I', bytes.fromhex(reply[5:]))))
                        record['cores'] = words
                        runner.require(not any(w[0] == 0x42414421 for w in words),
                                       f'DMA policy predicate failure: {words}')
                        if all(w[0] == 0x444f4e45 for w in words):
                            break
                        runner.require(process.poll() is None, 'premature DMA policy exit')
                        time.sleep(0.01)
                    else:
                        raise ValueError('DMA policy ten-second observer deadline')
                    runner.qmp_command(control, 'stop')
                    regs = runner.qmp_command(control, 'human-monitor-command',
                                              {'command-line': 'info registers -a'})
                    record['registers'] = regs
                    states = re.findall(r'XPSR=[^\r\n]+', regs)
                    runner.require(len(states) == 2 and all(' S priv-thread' in s for s in states),
                                   'both returned to Secure Thread')
                    for core in range(2):
                        expected = [0x444f4e45, 21, 4, 2, 6, 12, 6, 3, 3, 24, core] + [0] * 21
                        if args.unit == 'atomic':
                            expected = [0x444f4e45, 63, 39, 15, 3, 12, 6, 12,
                                        2, 0x83d149a7, core, 12] + [0] * 14 + [
                                        0x50003464, 5, symbols['s_store'],
                                        0xfffffff9, 0x8200, 0]
                        record.setdefault('expected_cores', []).append(expected)
                        runner.require(words[core] == expected,
                                       f'complete functional observation record: core{core}: '
                                       f'expected={expected}, observed={words[core]}')
                    runner.qmp_command(control, 'quit')
                process.wait(timeout=5)
                runner.require(process.returncode == 0, 'DMA policy clean teardown')
                runner.require('Sanitizer' not in logpath.read_text() and
                               'runtime error:' not in logpath.read_text(), 'sanitizer diagnostics')
                runner.require(runner.tree_id() == tree and runner.sha(args.qemu) == binary,
                               'source/binary changed during run')
                record['status'] = 'passed'
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
                record['exitcode'] = process.returncode
                record['wall_seconds'] = time.monotonic() - start
                record['log'] = logpath.read_text()
                (args.output / 'summary.json').write_text(json.dumps(records, indent=2) + '\n')
    if args.unit == 'atomic':
        print('PASS both cores/profiles: 252 alias probes; storage/caller denial/WC/trigger/abort discrimination')
    else:
        print('PASS both cores/profiles: mixed NS bitmaps; 48 live MPU changes, 96 peer completions')


if __name__ == '__main__':
    main()
