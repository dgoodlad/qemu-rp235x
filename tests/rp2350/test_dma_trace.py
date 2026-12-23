#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Checked DMA trace provenance across RX success/error and self-abort/reset."""
import argparse
import json
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time


def run(binary, output, profile, traced):
    name = f'{profile}-{"trace" if traced else "control"}'
    trace = output / f'{name}.trace'
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        args = [str(binary), '-M',
                f'rp2350,silicon-profile={profile}',
                '-accel', 'qtest', '-display', 'none', '-serial', 'none',
                '-monitor', 'none', '-qtest-log', '/dev/null', '-qtest',
                f'unix:{directory}/qtest,server=on,wait=off', '-qmp',
                f'unix:{directory}/qmp,server=on,wait=off']
        if traced:
            args += ['-trace', 'enable=rp2350_dma_*', '-D', str(trace)]
        with (output / f'{name}.log').open('w') as log:
            process = subprocess.Popen(args, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 5
                while not (directory / 'qtest').exists():
                    assert (process.poll() is None and
                            time.monotonic() < deadline)
                    time.sleep(.01)
                with socket.socket(socket.AF_UNIX) as qtest, \
                        socket.socket(socket.AF_UNIX) as qmp:
                    qtest.settimeout(2)
                    qmp.settimeout(2)
                    qtest.connect(str(directory / 'qtest'))
                    qmp.connect(str(directory / 'qmp'))
                    stream = qtest.makefile('rwb', buffering=0)
                    control = qmp.makefile('rwb', buffering=0)
                    json.loads(control.readline())

                    def command(text):
                        stream.write((text + '\n').encode())
                        reply = stream.readline().decode().strip()
                        assert reply.startswith('OK'), reply
                        return reply

                    def write(address, value):
                        command(f'writel {address:#x} {value:#x}')

                    def read(address):
                        reply = command(f'readl {address:#x}')
                        return int(reply.split()[1], 16)

                    def transfer(source, dest, treq):
                        write(0x50000000, source)
                        write(0x50000004, dest)
                        write(0x50000008, 1)
                        write(0x5000000c, (treq << 17) | 9)
                        command('clock_step 10000')

                    def rx(value, dest):
                        write(0x50200010, value)
                        for instruction in (0x80a0, 0xa0c7, 0x8020):
                            write(0x502000d8, instruction)
                        transfer(0x50200020, dest, 4)

                    write(0x40023000, 0x3804)
                    rx(0x964ac731, 0x20081004)
                    assert read(0x20081004) == 0x964ac731
                    assert read(0x50000008) == 0
                    # New binding/producer process state is not required for
                    # the same RX source after finite completion.
                    rx(0x5db29e63, 0x60000000)
                    assert read(0x5000000c) & (1 << 29)
                    assert read(0x5020000c) == 0
                    # No offered credit remains when clearing the write error.
                    write(0x40022000, 4)
                    write(0x40023000, 4)
                    write(0x20081000, 1)
                    transfer(0x20081000, 0x50000464, 63)
                    assert not read(0x5000000c) & (1 << 26)
                    write(0x20081000, 4)
                    transfer(0x20081000, 0x40022000, 63)
                    assert read(0x40020000) & 4
                    observed = [read(0x20081004), read(0x5020000c)]
                    for request in ('qmp_capabilities', 'quit'):
                        message = json.dumps({'execute': request}) + '\n'
                        control.write(message.encode())
                        while True:
                            response = json.loads(control.readline())
                            if 'return' in response:
                                break
                assert process.wait(timeout=5) == 0
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
    if traced:
        rows = []
        for line in trace.read_text().splitlines():
            match = re.search(r'rp2350_dma_(\w+) (.*)', line)
            assert match, line
            fields = re.findall(r'(\w+)=(0x[0-9a-f]+|\d+)', match[2])
            row = {key: int(value, 0) for key, value in fields}
            rows.append((match[1], row))
        assert [r['seq'] for _, r in rows] == list(range(1, len(rows) + 1))
        assert rows[0] == ('frame', {'seq': 1, 'end': 0, 'issues': 0})
        assert rows[-1][0] == 'frame' and rows[-1][1]['end'] == 1
        assert rows[-1][1]['issues'] == 4
        issues = [r for kind, r in rows if kind == 'issue']
        assert [r['id'] for r in issues] == [1, 2, 3, 4]
        for issue in issues:
            assert (issue['channel'] == 0 and issue['size'] == 4 and
                    issue['attrs'] == 0xa)
        assert issues[0]['source'] == issues[1]['source'] == 4
        assert issues[0]['generation'] == issues[1]['generation']
        assert issues[1]['token'] == issues[0]['token'] + 1
        buses = {i: [r for kind, r in rows if kind == 'bus' and r['id'] == i]
                 for i in range(1, 5)}
        for i, value in ((1, 0x964ac731), (2, 0x5db29e63)):
            assert len(buses[i]) == 2
            assert buses[i][0]['address'] == 0x50200020
            assert buses[i][0]['data'] == value and buses[i][0]['result'] == 0
            assert buses[i][0]['accessed'] == 1
            assert buses[i][1]['data'] == value and buses[i][1]['write'] == 1
        assert (buses[1][1]['address'] == 0x20081004 and
                buses[1][1]['result'] == 0)
        assert (buses[2][1]['address'] == 0x60000000 and
                buses[2][1]['result'] != 0)
        for i, dest in ((3, 0x50000464), (4, 0x40022000)):
            assert buses[i][1]['address'] == dest and buses[i][1]['result'] == 0
        ends = [r for kind, r in rows if kind == 'end']
        assert [r['interrupted'] for r in ends] == [0, 0, 1, 1]
        assert ends[1]['errors'] & (1 << 29)
        print(name, len(rows),
              'complete trace records; RX/error/abort/reset passed')
    return observed


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for profile in ('a2', 'a4-control'):
        assert run(args.qemu.resolve(), args.output, profile, True) == run(
            args.qemu.resolve(), args.output, profile, False)
    print('PASS: traced and untraced observable controls match')
