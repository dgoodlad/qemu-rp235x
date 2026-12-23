#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only PROC1 reset hold/release, SEV and peer-continuity regression."""
import argparse
import json
from pathlib import Path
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
    elf = args.output.resolve() / 'proc1-hold.elf'
    subprocess.run([
        'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-ffreestanding',
        '-fno-builtin', '-Os', '-g', '-nostdlib',
        f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}',
        str(runner.HERE / 'proc1-hold.S'), str(runner.HERE / 'proc1-hold.c'),
        '-o', str(elf)], check=True)
    records = []
    for profile in ('a2', 'a4-control'):
        record = {'kind': 'host-only-proc1-hold', 'profile': profile,
                  'status': 'failed', 'qemu_sha256': runner.sha(args.qemu),
                  'elf_sha256': runner.sha(elf)}
        records.append(record)
        logpath = args.output / f'{profile}.log'
        with tempfile.TemporaryDirectory(prefix='rp2350-hold-') as temp, \
                logpath.open('w+') as log:
            path = Path(temp)
            process = subprocess.Popen([
                str(args.qemu.resolve()), '-M',
                f'rp2350,silicon-profile={profile}',
                '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                '-display', 'none', '-serial', 'none', '-monitor', 'none',
                '-kernel', str(elf), '-qmp',
                f'unix:{path / "qmp"},server=on,wait=off', '-qtest',
                f'unix:{path / "qtest"},server=on,wait=off', '-qtest-log',
                '/dev/null'], stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 10
                with runner.qemu_socket(path / 'qtest', process, deadline) as client:
                    stream = client.makefile('rwb', buffering=0)
                    while time.monotonic() < deadline:
                        stream.write(b'read 0x20002000 28\n')
                        reply = stream.readline().decode().strip()
                        runner.require(reply.startswith('OK 0x'), reply)
                        words = list(struct.unpack('<7I', bytes.fromhex(reply[5:])))
                        record['words'] = words
                        runner.require(words[0] != 0x42414421,
                                       f'guest predicate {words[1]} failed')
                        if words[0] == 0x444f4e45:
                            break
                        runner.require(process.poll() is None, 'guest exit')
                        time.sleep(0.01)
                    else:
                        raise ValueError('ten-second completion deadline')
                runner.require(words[1:4] == [0, 1, 2] and
                               words[5:] == [0x8000, 0x1000000],
                               'boot counts, peer IRQ and release readiness')
                record['registers'] = runner.qmp_registers(path / 'qmp', process, deadline)
                record['status'] = 'completed'
            except (ValueError, OSError) as error:
                record['error'] = str(error)
            finally:
                runner.finish_process(process, record, log)
    (args.output / 'result.json').write_text(json.dumps(records, indent=2) + '\n')
    print(json.dumps([{'profile': r['profile'], 'status': r['status'],
                       'error': r.get('error')} for r in records]))
    return int(any(r['status'] != 'completed' for r in records))


if __name__ == '__main__':
    raise SystemExit(main())
