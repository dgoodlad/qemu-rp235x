#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Finite actual CPU ROM data/TT boundaries; unchanged ROM, RAM boot."""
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
    parser.add_argument('--profile', choices=['a2', 'a4-control'], action='append')
    parser.add_argument('--caller', choices=['sp', 'su', 'nsp', 'nsu'], default='sp')
    parser.add_argument('--mpu', action='store_true', help='finite caller MPU off/on/off control')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.mpu and args.caller == 'sp':
        parser.error('--mpu requires --caller su, nsp or nsu')
    args.output.mkdir(parents=True, exist_ok=True)
    callers = args.caller != 'sp'
    elf = args.output.resolve() / f'rom-boundaries-{args.caller}.elf'
    linker = 'dma-cpu-ns.ld' if callers else 'fetch-normal.ld'
    startup = 'dma-cpu-ns.S' if callers else 'fetch-normal.S'
    source = 'rom-callers.c' if callers else 'rom-boundaries.c'
    subprocess.run([
        'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
        '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
        f'-DCALLER={dict(su=0, nsp=1, nsu=2).get(args.caller, 0)}',
        f'-DROM_MPU={int(args.mpu)}',
        '-Wl,--section-start=.caller_vectors=0x20003000',
        f'-Wl,-T,{runner.HERE / linker}',
        str(runner.HERE / startup), str(runner.HERE / source),
        '-o', str(elf)], check=True)
    tree, binary = runner.tree_id(), runner.sha(args.qemu)
    addresses = [(0x42fc, 4), (0x42ff, 1), (0x4300, 4), (0x7dfc, 4),
                 (0x7dff, 1), (0x7e00, 4), (0x7ffc, 4), (0x7fff, 1),
                 (0x8000, 1), (0x8000, 4), (0xc2ff, 1), (0xc300, 4),
                 (0xfdff, 1), (0xfe00, 4), (0xffff, 1), (0x10000, 4),
                 (0x0fffffff, 1)]
    records = []
    roms = [('a2', args.rom_a2,
             '196c503fbb17b2ad21a1f496574786af698f9376af9a5f79e5e75293c9e12191'),
            ('a4-control', args.rom_a4,
             'c5f9c48c6539f043c423344a53ceaea3774dd1e4c337af49da741a5d259c84bc')]
    for profile, rom, pin in roms:
        if args.profile and profile not in args.profile:
            continue
        runner.require(runner.sha(rom) == pin, 'unchanged pinned ROM')
        rom_bytes = rom.read_bytes()
        record = {'profile': profile, 'caller': args.caller, 'mpu': args.mpu,
                  'semantic_passed': False, 'diagnostics_clean': False,
                  'tree_sha256': tree, 'qemu_sha256': binary, 'rom_sha256': pin,
                  'guest_sha256': runner.sha(elf)}
        records.append(record)
        logpath = args.output / f'{profile}.log'
        with tempfile.TemporaryDirectory(prefix='rp2350-rom-boundary-') as temp, logpath.open('w+') as log:
            path = Path(temp)
            command = [str(args.qemu.resolve()), '-M',
                       f'rp2350,silicon-profile={profile}', '-accel',
                       'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                       '-display', 'none', '-serial', 'none', '-monitor', 'none',
                       '-kernel', str(elf), '-bios', str(rom.resolve()),
                       '-qmp', f'unix:{path / "qmp"},server=on,wait=off',
                       '-qtest', f'unix:{path / "qtest"},server=on,wait=off',
                       '-qtest-log', '/dev/null']
            record['command'] = command
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 10
                while not (path / 'qtest').exists():
                    runner.require(process.poll() is None and time.monotonic() < deadline,
                                   'ROM boundary startup')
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

                    def read(address, length):
                        stream.write(f'read {address:#x} {length}\n'.encode())
                        reply = stream.readline().decode().strip()
                        runner.require(reply.startswith('OK 0x'), reply)
                        return bytes.fromhex(reply[5:])

                    while time.monotonic() < deadline:
                        rows = [list(struct.unpack('<128I', read(
                            (0x20002400 + c * 0x200) if callers else (0x20002000 + c * 0x400), 512)))
                                for c in (0, 1)]
                        record['cores'] = rows
                        marker = 7 if callers else 0
                        runner.require(all(r[marker] != 0x42414421 for r in rows),
                                       f'guest classified failure: {[r[:10] for r in rows]}')
                        if all(r[marker] == 0x444f4e45 for r in rows):
                            break
                        runner.require(process.poll() is None, 'premature exit')
                        time.sleep(0.01)
                    else:
                        raise ValueError('ROM boundary ten-second observer deadline')
                    runner.qmp_command(control, 'stop')
                    for core, row in enumerate(rows):
                        if callers:
                            user = int(args.caller != 'nsp')
                            ns = args.caller != 'su'
                            caller_addresses = [(0x42fe, 2), (0x4300, 4), (0x7dfe, 2),
                                                (0x7e00, 4), (0x7ffe, 2), (0x7fff, 1),
                                                (0x8000, 2), (0xc300, 4), (0xfdfe, 2),
                                                (0xfe00, 4), (0xffff, 1)]
                            if args.mpu:
                                caller_addresses = [(a, 4) for a in (0x42fc, 0x4300, 0x7e00)] * 3
                            faults = 0
                            for i, (address, width) in enumerate(caller_addresses):
                                o = row[32 + i * 8:40 + i * 8]
                                secure = address in (0x7e00, 0x7ffe, 0x7fff, 0xfe00, 0xffff)
                                denied = address >= 0x8000 or (ns and secure)
                                enabled = args.mpu and i // 3 == 1
                                mpu_read_denied = enabled and address == 0x4300 and user
                                mpu_write_denied = enabled and address == 0x4300
                                faults += 2 * (denied or mpu_read_denied) + (denied or mpu_write_denied)
                                denied = denied or mpu_read_denied
                                value = (0x6d10e953 if denied else
                                         int.from_bytes(rom_bytes[address:address + width], 'little'))
                                # Arm KA001316: SU TT exposes only security,
                                # NSP only MPU, NSU nothing. Off-phase R/RW=1.
                                tt = (0 if user else 0xc0000) if ns else (
                                    0x02c20300 if secure else 0x400000)
                                if enabled and ns and not user:
                                    # MPU region1/3 user RW, region2 privileged RO;
                                    # MRVALID bit16, R/RW bits18/19. No SAU claim.
                                    tt = {0x42fc: 0xd0001, 0x4300: 0x50002, 0x7e00: 0xd0003}[address]
                                top = (0x20070000 if ns else 0x20080000) - core * 0x1000
                                runner.require(o[:2] == [user, 0] and
                                               (o[2] == top if ns else top - 0x800 <= o[2] < top) and
                                               o[3:] == [tt, value, value, faults, 0 if ns else (i + 1) * 3],
                                               f'{args.caller} actual context/TT/data at {address:#x}')
                            actions = len(caller_addresses) * 3
                            mpu_faults = (3 if user else 1) if args.mpu else 0
                            runner.require(row[1:3] == [faults, 0 if ns else actions] and
                                           row[6] == 0 and row[10:14] ==
                                           [actions, core, dict(su=0, nsp=1, nsu=2)[args.caller], 0x13579bdf ^ core] and
                                           row[14:17] == [0, 0, 0] and
                                           row[17:20] == [0, mpu_faults, mpu_faults if ns else 0] and
                                           row[127] == 0x2468ace0 ^ core,
                                           'complete caller actions, returns, peer/core guards')
                            continue
                        runner.require(row[1] == 31 and row[7:10] == [0, core, 0x13579bdf ^ core],
                                       'complete classified faults and independent core guard')
                        for i, (address, width) in enumerate(addresses):
                            observed = row[16 + i * 5:21 + i * 5]
                            denied = i >= 8
                            value = (0x6d10e953 if denied else
                                     int.from_bytes(rom_bytes[address:address + width], 'little'))
                            nsc = address in (0x7e00, 0x7ffc, 0x7fff, 0xfe00, 0xffff, 0x0fffffff)
                            runner.require(observed[0] == address and observed[2:] ==
                                           [value, value, max(0, i - 7) * 3],
                                           f'CPU data/ignored store/absent storage at {address:#x}')
                            # Exempt DATA preserves the actual Secure caller's
                            # attribution, as cases 3, 7 and 44 require.
                            # Non-exempt NSC additionally reports IRVALID/region2.
                            runner.require(observed[1] & 0xc00000 == (0xc00000 if nsc else 0x400000),
                                           f'TT data security/IRVALID at {address:#x}')
                            if nsc:
                                runner.require(observed[1] >> 24 == 2, 'ROM NSC IREGION2')
                        runner.require(row[104:108] == [28, 29, 30, 31],
                                       'four exact INVTRAN fetches, not absent-storage bus inference')
                    runner.require(read(0, 32768) == rom_bytes,
                                   'whole unchanged ROM backing, including asymmetric neighbors')
                    if callers:
                        runner.require(read(0x20002800, 8) == struct.pack('<II', 0x59a7c31e, 0x8e246db5),
                                       'independent asymmetric peer canaries')
                    record['registers'] = runner.qmp_command(
                        control, 'human-monitor-command', {'command-line': 'info registers -a'})
                    states = re.findall(r'XPSR=[^\r\n]+', record['registers'])
                    runner.require(len(states) == 2 and all(' S priv-thread' in s for s in states),
                                   'both actual CPU callers returned to Secure privileged Thread')
                    runner.qmp_command(control, 'quit')
                process.wait(timeout=5)
                runner.require(process.returncode == 0, 'clean backend teardown')
                runner.require(runner.tree_id() == tree and runner.sha(args.qemu) == binary and
                               runner.sha(rom) == pin, 'inputs unchanged')
                record['semantic_passed'] = True
            except Exception as error:
                record['error'] = str(error)
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
                record['exitcode'] = process.returncode
                record['log'] = logpath.read_text()
                record['diagnostics_clean'] = ('Sanitizer' not in record['log'] and
                                               'WARNING: ASan' not in record['log'] and
                                               'runtime error:' not in record['log'])
                (args.output / 'summary.json').write_text(json.dumps(records, indent=2) + '\n')
    print(f'ROM boundaries: {sum(r["semantic_passed"] for r in records)}/{len(records)} semantic; '
          f'{sum(r["diagnostics_clean"] for r in records)}/{len(records)} diagnostic-clean')
    raise SystemExit(0 if all(r['semantic_passed'] and r['diagnostics_clean'] for r in records) else 1)


if __name__ == '__main__':
    main()
