#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check four host-timing faults under icount, each on a small ROM-less guest.

An RCU wait, a watchdog chip reset, WFI after an interrupt and a gdb breakpoint.
A pass does not show that other two-core runs are repeatable."""
import argparse
import json
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time

import run as runner

MIX = 0x20001000
LIMIT_S = 20


class Guest:
    """One accurate two-core boot of an icount-repeat.S case."""
    def __init__(self, qemu, elf, *extra):
        self.temp = tempfile.TemporaryDirectory(prefix='rp2350-repeat-')
        path = Path(self.temp.name)
        self.gdb = path / 'gdb'
        self.process = subprocess.Popen([
            str(qemu), '-M', 'rp2350', '-accel', 'tcg,thread=single',
            '-icount', 'shift=0,sleep=off', '-display', 'none', '-serial', 'none',
            '-monitor', 'none', '-S', '-kernel', str(elf),
            '-run-with', 'exit-with-parent=on',
            '-qmp', f'unix:{path / "qmp"},server=on,wait=off',
            '-gdb', f'unix:{self.gdb},server=on,wait=off'],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.deadline = time.monotonic() + LIMIT_S
        self.socket = runner.qemu_socket(path / 'qmp', self.process, self.deadline)

    def __enter__(self):
        self.stream = self.socket.__enter__().makefile('rwb', buffering=0)
        json.loads(self.stream.readline())
        self.cmd('qmp_capabilities')
        return self

    def __exit__(self, *error):
        self.socket.__exit__(*error)
        self.process.kill()
        self.process.wait()
        self.temp.cleanup()

    def cmd(self, name, **arguments):
        return runner.qmp_command(self.stream, name, arguments)

    def words(self, count=4):
        reply = self.cmd('human-monitor-command', **{'command-line': f'xp /{count}wx {MIX:#x}'})
        return [int(word, 16) for word in re.findall(r' 0x([0-9a-f]{8})', reply)]

    def clock(self):
        return self.cmd('qom-get', path='/machine', property='virtual-clock-ns')

    def until(self, done, poll=lambda: None):
        while not done(words := self.words()):
            runner.require(time.monotonic() < self.deadline, f'deadline: {words}')
            poll()
            time.sleep(0.01)
        return words


def rcu(boot):
    """A failing device_add waits for RCU, which must not end a core's turn."""
    def poke(guest):
        guest.stream.write(b'{"execute": "device_add", "arguments": {"driver": "none-such"}}\n')
        while b'"error"' not in guest.stream.readline():
            pass

    results = set()
    for poked in (False, True, True, True):
        with boot(1) as guest:
            guest.cmd('cont')
            words = guest.until(lambda w: w[1] == 0x0101,
                                (lambda: poke(guest)) if poked else lambda: None)
            results.add(words[0])
    runner.require(len(results) == 1, f'interleaving varies: {sorted(map(hex, results))}')


def chip_reset(boot):
    """No core runs on after the request, and core 0 starts first."""
    faults = []
    for case in (2, 3):
        results = set()
        for _ in range(6):
            with boot(case) as guest:
                guest.cmd('cont')
                words = guest.until(lambda w: w[3] >= 0x10)
                results.add((hex(words[0]), hex(words[3])))
        if len(results) != 1 or any(order != '0x12' for _, order in results):
            faults.append(f'case {case}: want one state with order 0x12, got {sorted(results)}')
    runner.require(not faults, '; '.join(faults))


def wfi_after_interrupt(boot):
    """An interrupt sets the event register; WFI must sleep regardless."""
    with boot(4) as guest:
        guest.cmd('cont')
        ticks, wakes, *_ = guest.until(lambda w: w[0] >= 20)
        runner.require(abs(ticks - wakes) <= 1, f'{wakes} WFI returns for {ticks} interrupts')


def breakpoint_clock(boot, stop):
    """A debug stop must not warp to the next timer, here 20 ms away."""
    with boot(5) as guest, socket.socket(socket.AF_UNIX) as gdb:
        gdb.settimeout(LIMIT_S)
        gdb.connect(str(guest.gdb))
        data = b''
        for packet in (b'?', b'Z0,%x,2' % stop, b'c'):
            gdb.sendall(b'$%s#%02x' % (packet, sum(packet) & 0xff))
            while not (reply := re.search(rb'\$([^#]*)#..', data)):
                data += gdb.recv(4096)
            data = data[reply.end():]
            gdb.sendall(b'+')
        now = guest.clock()
        runner.require(reply[1].startswith(b'T05') and now < 2_000_000,
                       f'stopped with {reply[1]} at {now} ns')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    qemu, elves = args.qemu.resolve(), {}
    for case in range(1, 6):
        elves[case] = args.output.resolve() / f'icount-repeat{case}.elf'
        subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-nostdlib',
                        f'-Wa,--defsym,CASE={case}', '-Wl,-Ttext=0x20000000,-e,0x20000000',
                        str(runner.HERE / 'icount-repeat.S'), '-o', str(elves[case])], check=True)
    symbols = subprocess.check_output(['arm-none-eabi-nm', str(elves[5])], text=True)
    stop = int(re.search(r'^(\w+) T stop$', symbols, re.M)[1], 16)

    def boot(case):
        return Guest(qemu, elves[case])

    failed = 0
    for check, extra in ((rcu, ()), (chip_reset, ()), (wfi_after_interrupt, ()),
                         (breakpoint_clock, (stop,))):
        try:
            check(boot, *extra)
            print(f'PASS {check.__name__}')
        except (ValueError, OSError) as error:
            failed = 1
            print(f'FAIL {check.__name__}: {error}')
    return failed


if __name__ == '__main__':
    raise SystemExit(main())
