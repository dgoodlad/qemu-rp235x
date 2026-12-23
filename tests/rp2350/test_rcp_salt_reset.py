#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Which RCP salts a core 0 reset and a core 1 reset clear."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import time

import run as runner

NAMES = {0xa500a500: 'valid', 0x00c300c3: 'invalid'}
STAGES = ('seeded', 'core 1 SYSRESETREQ', 'core 1 PSM force-off',
          'core 0 SYSRESETREQ', 'reseeded')
BOTH, NEITHER = ('valid',) * 2, ('invalid',) * 2
# (core 0's salt, core 1's salt) after each stage. A4 silicon supports the
# a4-control row. No A2 has been measured, so a2 keeps the older convention.
EXPECTED = {
    'a4-control': (BOTH, BOTH, BOTH, NEITHER, BOTH),
    'a2': (BOTH, ('valid', 'invalid'), ('valid', 'invalid'), ('invalid', 'valid'), BOTH),
}


def observe(qemu, elf, profile, record, log):
    with tempfile.TemporaryDirectory(prefix='rp2350-salt-') as temp:
        path = Path(temp) / 'qtest'
        process = subprocess.Popen([
            str(qemu.resolve()), '-M', f'rp2350,silicon-profile={profile}',
            '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
            '-display', 'none', '-serial', 'none', '-monitor', 'none',
            '-kernel', str(elf), '-qtest', f'unix:{path},server=on,wait=off',
            '-qtest-log', '/dev/null'], stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            with runner.qemu_socket(path, process, deadline) as client:
                stream = client.makefile('rwb', buffering=0)
                while time.monotonic() < deadline:
                    stream.write(b'read 0x20002000 52\n')
                    reply = stream.readline().decode().strip()
                    runner.require(reply.startswith('OK 0x'), reply)
                    words = struct.unpack('<13I', bytes.fromhex(reply[5:]))
                    record['words'] = words
                    runner.require(words[0] != 0x42414421, 'unexpected guest exception')
                    if words[0] == 0x444f4e45:
                        return words
                    time.sleep(0.01)
            raise ValueError('ten-second completion deadline')
        finally:
            runner.finish_process(process, record, log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    elf = args.output.resolve() / 'rcp-salt-reset.elf'
    subprocess.run([
        'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-ffreestanding',
        '-fno-builtin', '-Os', '-g', '-nostdlib', '-Wall', '-Wextra', '-Werror',
        f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}', str(runner.HERE / 'proc1-hold.S'),
        str(runner.HERE / 'rcp-salt-reset.c'), '-o', str(elf)], check=True)
    records = []
    for profile, expected in EXPECTED.items():
        record = {'profile': profile, 'qemu_sha256': runner.sha(args.qemu),
                  'elf_sha256': runner.sha(elf), 'errors': []}
        records.append(record)
        try:
            with (args.output / f'{profile}.log').open('w+') as log:
                words = observe(args.qemu, elf, profile, record, log)
            runner.require('error' not in record, record.get('error'))
            runner.require(words[1:3] == (2, 3), f'boot counts {words[1:3]}')
            pairs = [tuple(NAMES.get(word, hex(word)) for word in words[i:i + 2])
                     for i in range(3, 13, 2)]
            record['salts'] = dict(zip(STAGES, pairs))
            record['errors'] = [f'after {stage}: salts {got}, want {want}' for stage, got, want
                                in zip(STAGES, pairs, expected) if got != want]
        except (ValueError, OSError) as error:
            record['errors'].append(str(error))
        for error in record['errors'] or ['PASS']:
            print(f'{profile}: {error}')
    (args.output / 'result.json').write_text(json.dumps(records, indent=2) + '\n')
    return int(any(record['errors'] for record in records))


if __name__ == '__main__':
    raise SystemExit(main())
