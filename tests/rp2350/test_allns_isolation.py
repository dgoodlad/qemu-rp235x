#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Actual guest-only ALLNS1/unchanged-ENABLE control, both cores and pinned ROMs."""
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
    parser.add_argument('--rom-a2', type=Path, required=True)
    parser.add_argument('--rom-a4', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    # These are whole routine entries in the unchanged published images, not
    # table exports, skipped checks, replacement code or executable RAM aliases.
    roms = [('a2', args.rom_a2, 0x33e1,
             '196c503fbb17b2ad21a1f496574786af698f9376af9a5f79e5e75293c9e12191'),
            ('a4-control', args.rom_a4, 0x3311,
             'c5f9c48c6539f043c423344a53ceaea3774dd1e4c337af49da741a5d259c84bc')]
    for _, rom, _, sha in roms:
        runner.require(runner.sha(rom) == sha, 'exact published ROM required')
    tree, binary = runner.tree_id(), runner.sha(args.qemu)
    image = bytearray(4 * 1024 * 1024)
    struct.pack_into('<I', image, 0, 0x17c349a5)
    struct.pack_into('<I', image, 4096, 0xb5317ea9)
    flash = args.output.resolve() / 'flash.bin'
    flash.write_bytes(image)
    records = []
    for profile, rom, entry, rom_sha in roms:
        for core in range(2):
            for mode in (1, 2):
                name = f'{profile}-core{core}-ctrl{mode}'
                elf = args.output.resolve() / f'{name}.elf'
                subprocess.run([
                    'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
                    '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
                    f'-DACTIVE_CORE={core}', f'-DMODE={mode}', f'-DROM_ENTRY={entry}',
                    '-Wl,--section-start=.allns_vectors=0x20003000',
                    '-Wl,--section-start=.allns_ns=0x20005000',
                    f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}',
                    str(runner.HERE / 'dma-cpu-ns.S'),
                    str(runner.HERE / 'allns-isolation.c'), '-o', str(elf)], check=True)
                record = {'kind': 'host-only-allns-isolation', 'profile': profile,
                          'core': core, 'ctrl': mode, 'status': 'failed',
                          'provenance': {'tree_sha256': tree, 'qemu_sha256': binary,
                                         'rom_sha256': rom_sha, 'rom_entry': entry,
                                         'elf_sha256': runner.sha(elf),
                                         'flash_sha256': runner.sha(flash)}}
                records.append(record)
                logpath = args.output / f'{name}.log'
                with tempfile.TemporaryDirectory(prefix='rp2350-allns-') as temp, logpath.open('w+') as log:
                    path = Path(temp)
                    command = [str(args.qemu.resolve()), '-M',
                               f'rp2350,silicon-profile={profile}',
                               '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                               '-display', 'none', '-serial', 'none', '-monitor', 'none',
                               '-kernel', str(elf), '-bios', str(rom.resolve()),
                               '-drive', f'if=none,id=f0,format=raw,readonly=on,file={flash}',
                               '-device', 'w25q32rv-jq-ro,bus=qmi0,drive=f0',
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
                                           'ALLNS guest startup')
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
                                stream.write(f'read {0x20002400 + core * 256:#x} 128\n'.encode())
                                reply = stream.readline().decode().strip()
                                runner.require(reply.startswith('OK 0x'), reply)
                                words = list(struct.unpack('<32I', bytes.fromhex(reply[5:])))
                                record['words'] = words
                                runner.require(words[0] != 0x42414421,
                                               f'ALLNS predicate failed: {words}')
                                if words[0] == 0x444f4e45:
                                    break
                                runner.require(process.poll() is None, 'premature ALLNS exit')
                                time.sleep(0.01)
                            else:
                                raise ValueError('ALLNS ten-second observer deadline')
                            runner.qmp_command(control, 'stop')
                            regs = runner.qmp_command(control, 'human-monitor-command',
                                                      {'command-line': 'info registers -a'})
                            record['registers'] = regs
                            states = re.findall(r'XPSR=[^\r\n]+', regs)
                            runner.require(len(states) == 2 and 'NS priv-thread' in states[core]
                                           and ' S priv-thread' in states[1-core],
                                           'active core NS Thread; peer remains Secure Thread')
                            symbols = {v[2]: int(v[0], 16) for line in subprocess.check_output(
                                ['arm-none-eabi-nm', str(elf)], text=True).splitlines()
                                if len(v := line.split()) == 3}
                            expected = [0x444f4e45, core, mode, entry, 0xb5317ea9, 0xc0000,
                                        0x6d10e953, 0x17c349a5 if mode == 2 else 0x6d10e953,
                                        # NS TT exposes MPU permissions, not SAU security.
                                        # Actual classified loads discriminate attribution.
                                        0xc0000, 1 if mode == 2 else 2,
                                        symbols['ns_before_load' if mode == 2 else 'ns_after_load'],
                                        0xffffffb9, 0x48, 0x10000000, 7, 16, 0xffffffb9,
                                        1, 0, mode, 0x17c349a5, 0x400000, 0, 0,
                                        0x20070000-core*0x1000, 0, 0, 0, 0, mode, 0, 0x7359a1ce]
                            runner.require(words == expected, 'complete ALLNS record mismatch')
                            runner.qmp_command(control, 'quit')
                        process.wait(timeout=5)
                        runner.require(process.returncode == 0, 'ALLNS clean teardown')
                        runner.require('Sanitizer' not in logpath.read_text() and
                                       'runtime error:' not in logpath.read_text(), 'sanitizer diagnostics')
                        runner.require(runner.tree_id() == tree and runner.sha(args.qemu) == binary
                                       and runner.sha(rom) == rom_sha, 'inputs changed during run')
                        record['status'] = 'passed'
                    finally:
                        if process.poll() is None:
                            process.terminate()
                            process.wait(timeout=5)
                        record['exitcode'] = process.returncode
                        record['wall_seconds'] = time.monotonic() - start
                        record['log'] = logpath.read_text()
                        (args.output / 'summary.json').write_text(json.dumps(records, indent=2) + '\n')
    print('PASS 8 complete ALLNS/ENABLE controls: both cores, exact A2 and A4 ROMs')


if __name__ == '__main__':
    main()
