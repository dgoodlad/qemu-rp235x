#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only actual read-only XIP callers, isolation and streaming checks."""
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
    parser.add_argument('--unit', choices=('isolation', 'streaming', 'secure-user', 'romd'),
                        default='isolation')
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = runner.tree_id()
    binary = runner.sha(args.qemu)
    records = []
    for profile in ('a2', 'a4-control'):
        source = {'isolation': 'xip-isolation.c', 'streaming': 'xip-stream.c', 'romd': 'xip-romd.c',
                  'secure-user': 'secure-user.c'}[args.unit]
        elf = args.output.resolve() / f'xip-{args.unit}-{profile}.elf'
        subprocess.run([
            'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
            '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
            f'-DA2={int(profile == "a2")}',
            '-Wl,--section-start=.xip_vectors=0x20003000',
            '-Wl,--section-start=.xip_text=0x20004000',
            f'-Wl,-T,{runner.HERE / "dma-cpu-ns.ld"}',
            str(runner.HERE / 'dma-cpu-ns.S'),
            str(runner.HERE / source), '-o', str(elf)], check=True)
        flash = args.output.resolve() / 'flash.bin'
        image = bytearray(4 * 1024 * 1024)
        struct.pack_into('<II', image, 0, 0x17c349a5, 0x8ef026db)
        struct.pack_into('<I', image, 8, 0x4770205a)  # MOVS R0,0x5a; BX LR.
        struct.pack_into('<I', image, 4096, 0xb5317ea9)
        struct.pack_into('<I', image, 4104, 0x477020a3)
        if args.unit == 'romd':
            struct.pack_into('<I', image, 8200, 0x4770203c)  # MOVS R0,0x3c; BX LR.
        if args.unit == 'streaming':
            struct.pack_into('<8I', image, 256, 0x17c349a5, 0x8ef026db,
                             0x6294b1e7, 0xd5037ac9, 0x48bf620d, 0xa6071bd3,
                             0x93e85c42, 0x0f42a6e1)
        flash.write_bytes(image)
        record = {'kind': f'host-only-xip-{args.unit}', 'profile': profile,
                  'status': 'failed', 'provenance': {
                      'tree_sha256': tree, 'qemu_sha256': binary,
                      'elf_sha256': runner.sha(elf), 'flash_sha256': runner.sha(flash)}}
        records.append(record)
        logpath = args.output / f'{profile}.log'
        with tempfile.TemporaryDirectory(prefix='rp2350-xip-') as temp, logpath.open('w+') as log:
            path = Path(temp)
            machine = f'rp2350,silicon-profile={profile}'
            asm = args.output.resolve() / f'{profile}.asm.log'
            if args.unit != 'romd':
                machine += ',xip-checked=on'
            process = subprocess.Popen([
                str(args.qemu.resolve()), '-M', machine,
                '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                '-display', 'none', '-serial', 'none', '-monitor', 'none',
                '-kernel', str(elf),
                '-drive', f'if=none,id=f0,format=raw,readonly=on,file={flash}',
                '-device', 'w25q32rv-jq-ro,bus=qmi0,drive=f0',
                '-qmp', f'unix:{path / "qmp"},server=on,wait=off',
                '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
                '-qtest-log', '/dev/null'] +
                (['-d', 'in_asm', '-D', str(asm)] if args.unit == 'romd' else []),
                stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 10
                while not (path / 'qtest').exists():
                    runner.require(process.poll() is None and time.monotonic() < deadline,
                                   'XIP isolation startup')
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
                    external_mapping_sent = False
                    while time.monotonic() < deadline:
                        words = []
                        for core in range(2):
                            stream.write(f'read {0x20002000 + core * 256:#x} 128\n'.encode())
                            reply = stream.readline().decode().strip()
                            runner.require(reply.startswith('OK 0x'), reply)
                            words.append(list(struct.unpack('<32I', bytes.fromhex(reply[5:]))))
                        record['cores'] = words
                        runner.require(not any(w[0] == 0x42414421 for w in words),
                                       f'XIP isolation predicate failure: {words}')
                        if (args.unit == 'romd' and not external_mapping_sent and
                                words[0][4] == 0x52454144):
                            for address, value in ((0x400d0034, 0x04000001),
                                                   (0x20002010, 0x474f2121)):
                                stream.write(f'writel {address:#x} {value:#x}\n'.encode())
                                runner.require(stream.readline().strip() == b'OK',
                                               'live host mapping mutation')
                            external_mapping_sent = True
                        if all(w[0] == 0x444f4e45 for w in words):
                            break
                        runner.require(process.poll() is None, 'premature XIP isolation exit')
                        time.sleep(0.01)
                    else:
                        raise ValueError('XIP isolation ten-second deadline')
                    runner.qmp_command(control, 'stop')
                    record['registers'] = runner.qmp_command(
                        control, 'human-monitor-command', {'command-line': 'info registers -a'})
                    ipsrs = [int(v, 16) & 0x1ff for v in re.findall(
                        r'XPSR=([0-9a-fA-F]+)', record['registers'])]
                    if args.unit in ('streaming', 'secure-user', 'romd'):
                        states = re.findall(r'XPSR=[^\r\n]+', record['registers'])
                        runner.require(ipsrs == [0, 0] and len(states) == 2 and
                                       all(' S priv-thread' in s for s in states),
                                       'both caller cores returned to Secure Thread')
                    else:
                        runner.require(ipsrs == [5, 5], 'both cores stopped in the expected fetch BusFault')
                    if args.unit == 'romd':
                        runner.require(external_mapping_sent, 'external mapping exercised')
                        expected_cores = [[0x444f4e45, 28, 0, 2] + [0] * 28,
                                          [0x444f4e45] + [0] * 31]
                    elif args.unit == 'secure-user':
                        expected_cores = [[0x444f4e45, 93, 93, 28, 49, 44,
                                           0xa8365be2 ^ core, 0x6fa927d1 ^ core,
                                           0xffffffff, 0xff, core, 0, 0,
                                           int(profile == 'a2'), 0x13579bdf, 0] +
                                          [0] * 16 for core in range(2)]
                    elif args.unit == 'streaming':
                        expected_cores = [[0x444f4e45, 48, 24, 12, 0, 12, 6, 6,
                                           8, 0x0f42a6e1, core, 12] + [0] * 20
                                          for core in range(2)]
                    else:
                        symbols = {v[2]: int(v[0], 16) for line in subprocess.check_output(
                            ['arm-none-eabi-nm', str(elf)], text=True).splitlines()
                            if len(v := line.split()) == 3}
                        expected = [0x444f4e45, 78, 30, 0, 0x40040004, 0, 0x8200,
                                    symbols['ns_store_instruction'], 0x40040004, 0, 268,
                                    int(profile == 'a2'), 0x5a, 0x5a, 4, 1,
                                    0x10000008, 5, 0x100, 0, 0, 0xfffffff9,
                                    0xb5317ea9, 0x17c349a5, 0xb5317ea9,
                                    4, 0, 0x1c000000, 0x8200, 0x1c000000,
                                    symbols['secure_store_instruction'], 1]
                        expected_cores = [expected, expected]
                    record['expected_cores'] = expected_cores
                    runner.require(words == expected_cores,
                                   f'complete observations: expected={expected_cores}, observed={words}')
                    runner.qmp_command(control, 'quit')
                process.wait(timeout=5)
                runner.require(process.returncode == 0, 'XIP isolation clean teardown')
                runner.require('Sanitizer' not in logpath.read_text() and
                               'runtime error:' not in logpath.read_text(), 'sanitizer diagnostics')
                if args.unit == 'romd':
                    record['quiet_translations'] = len(re.findall(
                        r'^0x10002008:', asm.read_text(), re.M))
                    runner.require(record['quiet_translations'] == 1,
                                   'maintenance without a pin change kept the image translation, '
                                   f'not {record["quiet_translations"]} translations')
                runner.require(runner.tree_id() == tree and runner.sha(args.qemu) == binary,
                               'source/binary changed during run')
                record['status'] = 'passed'
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
                record['exitcode'] = process.returncode
                record['log'] = logpath.read_text()
                (args.output / 'summary.json').write_text(json.dumps(records, indent=2) + '\n')
    print(f'PASS both cores/profiles: XIP {args.unit} complete records and classified callers')


if __name__ == '__main__':
    main()
