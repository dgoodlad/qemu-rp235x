#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only selected-A2 banked reset, shared IRQ and lock lifecycle check."""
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
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    elf = args.output.resolve() / 'reset-lifecycle.elf'
    subprocess.run([
        'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
        '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
        f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}',
        str(runner.HERE / 'reset-lifecycle.S'),
        str(runner.HERE / 'reset-lifecycle.c'), '-o', str(elf)], check=True)
    record = {'kind': 'host-only-reset-lifecycle', 'status': 'failed',
              'provenance': {'tree_sha256': runner.tree_id(),
                             'qemu_sha256': runner.sha(args.qemu),
                             'elf_sha256': runner.sha(elf)}}
    logpath = args.output / 'qemu.log'
    with tempfile.TemporaryDirectory(prefix='rp2350-reset-') as temp, logpath.open('w+') as log:
        path = Path(temp)
        process = subprocess.Popen([
            str(args.qemu.resolve()), '-M', 'rp2350,silicon-profile=a2',
            '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
            '-display', 'none', '-serial', 'none', '-monitor', 'none',
            '-kernel', str(elf), '-qmp', f'unix:{path / "qmp"},server=on,wait=off',
            '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
            '-qtest-log', '/dev/null'], stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not (path / 'qtest').exists():
                runner.require(process.poll() is None and time.monotonic() < deadline,
                               'lifecycle startup')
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
                                   f'lifecycle predicate failure: {words}')
                    if all(w[0] == 0x444f4e45 for w in words):
                        break
                    runner.require(process.poll() is None, 'premature lifecycle exit')
                    time.sleep(0.01)
                else:
                    raise ValueError('lifecycle ten-second deadline')
                runner.qmp_command(control, 'stop')
                record['registers'] = runner.qmp_command(control, 'human-monitor-command',
                                                         {'command-line': 'info registers -a'})
                expected = [0x444f4e45, 0x411fd210, 0x800, 0x800, 8] + (
                    [0, 0, 0, 0, 0, 1, 0, 0, 0, 0] * 2) + [3, 3, 0, 0, 0, 0, 0]
                runner.require(all(w == expected for w in words), 'complete raw lifecycle records')
                ipsrs = [int(v, 16) & 0x1ff for v in re.findall(
                    r'XPSR=([0-9a-fA-F]+)', record['registers'])]
                runner.require(ipsrs == [0, 0], 'both cores finish in Thread')
                runner.qmp_command(control, 'quit')
            process.wait(timeout=5)
            runner.require(process.returncode == 0, 'clean backend teardown')
            runner.require(runner.tree_id() == record['provenance']['tree_sha256'],
                           'source changed during lifecycle run')
            log.flush()
            runner.require('Sanitizer' not in logpath.read_text() and
                           'runtime error:' not in logpath.read_text(),
                           'sanitizer diagnostics')
            record['status'] = 'passed'
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
            record['exitcode'] = process.returncode
            log.flush()
            record['log'] = logpath.read_text()
            (args.output / 'summary.json').write_text(json.dumps(record, indent=2) + '\n')
    print('PASS selected-A2 both-core identity, repeated banked reset, IRQ resampling and LOCK/CFGRESET retention')


if __name__ == '__main__':
    main()
