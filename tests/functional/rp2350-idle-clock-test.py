#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Accurate idle warps must not advance virtual time to the round-robin kick.

The race needs the main loop to check for idle CPUs after the last core halts
but before the vCPU thread retakes the BQL and disarms its 100 ms kick. That
window is a few microseconds, so polling alone hits it only on some hosts.
This test holds it open: core 1 counts down while a long monitor command keeps
the BQL, so core 1 halts during the command, the vCPU thread waits for the
BQL with the kick still armed, and the main loop's next idle check runs first.
Each boot checks that core 1 was counting down when the command started and
had finished when it ended, so a passing boot exercised the window."""
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time
import unittest

QEMU = Path(os.environ.get('QEMU', 'build/qemu-system-arm')).resolve()
# Each core reads SIO CPUID and increments byte [0x20000080 + CPUID], which a
# reset keeps, so after boot k both bytes read k + 1. Core 0 then halts; core 1
# first counts R3 down from 0x400000. Both wait in a WFI loop.
CODE = (0x4050f04f, 0x49056800, 0x32015c0a, 0xb118540a, 0x0380f44f,
        0xd1fd3b01, 0xe7fdbf30, 0x20000080)
KICK_NS = 100_000_000
BOOTS = 8
BOOT_LIMIT_S = 10
# Reads all 512 KiB of SRAM, holding the BQL for tens of milliseconds.
HOLD = 'xp /131072wx 0x20000000'


class QMP:
    def __init__(self, path, process):
        deadline = time.monotonic() + 10
        while True:
            self.socket = socket.socket(socket.AF_UNIX)
            try:
                self.socket.connect(path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                # The socket file can exist before QEMU listens on it.
                self.socket.close()
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('QMP not ready within 10 s')
                time.sleep(.01)
        self.socket.settimeout(10)
        self.stream = self.socket.makefile('rwb')
        if b'QMP' not in self.stream.readline():
            raise RuntimeError('no QMP greeting')
        self.cmd('qmp_capabilities')

    def cmd(self, name, **arguments):
        self.stream.write(json.dumps({'execute': name, 'arguments': arguments}).encode() + b'\n')
        self.stream.flush()
        while True:
            reply = json.loads(self.stream.readline() or b'{"error": "closed"}')
            if 'return' in reply:
                return reply['return']
            if 'error' in reply:
                raise RuntimeError(reply['error'])

    def hmp(self, line):
        return self.cmd('human-monitor-command', **{'command-line': line})

    def clock(self):
        return self.cmd('qom-get', path='/machine', property='virtual-clock-ns')

    def boots(self):
        """Both cores' completion counts, CPU0 then CPU1."""
        return tuple(int(word, 16) for word in self.hmp('xp /2bx 0x20000080').split(':')[1].split())

    def core1_r3(self):
        return int(re.search(r'R03=([0-9a-f]{8})', self.hmp('info registers -a').split('CPU#1')[1]).group(1), 16)


class IdleClock(unittest.TestCase):
    def test_accurate_idle_pair_never_reaches_the_kick(self):
        image = struct.pack('<I', 0x20040000) + struct.pack('<I', 0x20000041) * 15
        image += struct.pack(f'<{len(CODE)}I', *CODE)
        with tempfile.TemporaryDirectory(prefix='idle-clock-') as directory:
            kernel, endpoint = Path(directory, 'idle.bin'), str(Path(directory, 'qmp'))
            kernel.write_bytes(image)
            process = subprocess.Popen([str(QEMU), '-machine', 'rp2350',
                '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                '-kernel', str(kernel), '-display', 'none', '-serial', 'none',
                '-monitor', 'none', '-S', '-qmp', f'unix:{endpoint},server=on,wait=off'],
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            try:
                qmp = QMP(endpoint, process)
                for boot in range(BOOTS):
                    start = qmp.clock()
                    qmp.cmd('system_reset' if boot else 'cont')
                    self.assertEqual(qmp.cmd('query-status')['status'], 'running')
                    limit = time.monotonic() + BOOT_LIMIT_S
                    while qmp.boots() != (boot + 1, boot + 1):
                        self.assertLess(time.monotonic(), limit, f'boot {boot}: cores {qmp.boots()}')
                    # Core 1 must halt while the monitor holds the BQL.
                    before = qmp.core1_r3()
                    qmp.hmp(HOLD)
                    after = qmp.core1_r3()
                    self.assertTrue(before and not after,
                                    f'boot {boot}: core 1 R3 {before:#x} before, {after:#x} after the hold')
                    # Poll until the clock has been still for 50 ms of host time.
                    last, since = None, time.monotonic()
                    while time.monotonic() - since < .05:
                        self.assertLess(time.monotonic(), limit, f'boot {boot}: clock {last} ns')
                        now = qmp.clock()
                        if now != last:
                            last, since = now, time.monotonic()
                    # The countdown takes about 8 ms; a warp to the kick adds 100 ms.
                    self.assertLess(last - start, KICK_NS, f'boot {boot}: {last - start} ns')
                    self.assertEqual(qmp.cmd('query-status')['status'], 'running')
                qmp.cmd('quit')
                process.wait(timeout=10)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
                process.stderr.close()


if __name__ == '__main__':
    unittest.main()
