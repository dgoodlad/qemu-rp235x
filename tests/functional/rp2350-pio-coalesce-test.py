#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Full-trace check of pio-coalesce=skip against the accurate reference.

rp2350-pio-coalesce-guest.S runs on the accurate rp2350 machine
with SysTick and PIO0_IRQ_0 interrupts, a PIO input that the CPU flips, TX
and RX FIFO traffic, and register reads while skip may hold a span open.
With pio-coalesce=off and =skip, these must be identical:

- the trace of memory_region_ops_read/write, rp2350_pio_* and nvic_*
  events, line by line in order, without pid, time or MemoryRegion pointers,
  except the NVIC's exception entry and return bookkeeping (EXCEPTION
  below): deferred PIO cycles may run on either side of it, which no access
  can see (docs/specs/rp2350-pio.rst), so it is compared as its own sequence;
- the guest's logs in RAM and the virtual clock once the guest settles.

Skip must open spans and drain them at device accesses, and must not stop
with PIO-COALESCE-DIVERGE. pio-coalesce-mutant=6 disables that drain, so
deferred PIO cycles run after accesses to other devices that the reference
runs them before; its trace must differ, which shows the guest exercises
the merged order.

pio-coalesce=lookahead and lookahead-check run quiet stretches in one step, so
the per-cycle trace events in STEPS are missing for those cycles. Everything
else must match the reference in order, including rp2350_pio_observe, which
gives the cycle of every change to pins, IRQ flags and FIFO levels.

Needs arm-none-eabi-gcc on PATH. Usage:
QEMU=build/rp2350-runner/qemu-system-arm python3 THIS [-v]
"""
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
QEMU = Path(os.environ.get('QEMU', 'build/qemu-system-arm')).resolve()
EVENTS = 'rp2350_pio_*\nmemory_region_ops_read\nmemory_region_ops_write\nnvic_*\n'
STRIP = [re.compile(r'^\d+@[0-9.]+:'), re.compile(r' mr 0x[0-9a-f]+')]
DONE = 0x2350cafe
STEPS = re.compile(r'^rp2350_pio_(edge|sync|divider|exec|input) ')
EXCEPTION = re.compile(r'^nvic_(acknowledge_irq|complete_irq|get_pending_irq_info|'
                       r'irq_update|recompute_state)')


def build(directory):
    gcc = shutil.which('arm-none-eabi-gcc')
    if not gcc:
        raise RuntimeError('arm-none-eabi-gcc is not on PATH')
    elf = directory / 'guest.elf'
    subprocess.run([gcc, '-x', 'assembler-with-cpp', '-mcpu=cortex-m33', '-mthumb',
                    '-nostdlib', '-Wl,-Ttext=0x20000080',
                    '-Wl,--section-start=.vectors=0x20000000',
                    '-Wl,-e,Reset_Handler', '-Wl,--build-id=none',
                    str(HERE / 'rp2350-pio-coalesce-guest.S'), '-o', str(elf)],
                   check=True)
    return elf


class QMP:
    def __init__(self, path, process):
        deadline = time.monotonic() + 10
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                self.sock.close()
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('QMP startup failed')
                time.sleep(.01)
        self.sock.settimeout(60)
        self.stream = self.sock.makefile('rwb', buffering=0)
        self.stream.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, command, **arguments):
        self.stream.write(json.dumps({'execute': command,
                                      'arguments': arguments}).encode() + b'\n')
        while True:
            answer = json.loads(self.stream.readline())
            if 'return' in answer:
                return answer['return']
            if 'error' in answer:
                raise RuntimeError(answer)

    def words(self, address, count):
        text = self.cmd('human-monitor-command',
                        **{'command-line': f'xp /{count}wx {address:#x}'})
        return [int(w, 16) for line in text.splitlines()
                for w in line.split(':', 1)[1].split()]


def run(elf, directory, options):
    """Run until the guest halts with no timer left, then read its results."""
    directory.mkdir()
    (directory / 'events').write_text(EVENTS)
    qmp_path = directory / 'qmp'
    log = (directory / 'log').open('w+')
    process = subprocess.Popen(
        [str(QEMU), '-M', 'rp2350' + options, '-kernel', str(elf),
         '-display', 'none', '-serial', 'none', '-monitor', 'none',
         '-accel', 'tcg,thread=single', '-icount', 'shift=3,sleep=off', '-S',
         '-qmp', f'unix:{qmp_path},server=on,wait=off',
         '-trace', f'events={directory / "events"},file={directory / "trace"}'],
        stdout=log, stderr=log)
    qmp = None
    try:
        qmp = QMP(qmp_path, process)
        qmp.cmd('cont')
        clock, still, deadline = -1, time.monotonic(), time.monotonic() + 120
        while time.monotonic() - still < .5:
            if time.monotonic() > deadline:
                raise RuntimeError(f'{options}: clock never settled')
            now = qmp.cmd('qom-get', path='/machine', property='virtual-clock-ns')
            if now != clock:
                clock, still = now, time.monotonic()
            time.sleep(.02)
        qmp.cmd('stop')
        result = {'clock': clock,
                  'done': qmp.words(0x2001fff0, 1)[0],
                  'rounds': qmp.words(0x20010000, 42),
                  'handlers': qmp.words(0x20018000, 96)}
        qmp.cmd('quit')
        process.wait(30)
    finally:
        if qmp:
            qmp.sock.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        log.seek(0)
        result_log = log.read()
        log.close()
    result['returncode'] = process.returncode
    result['log'] = result_log
    stats = [line for line in result_log.splitlines()
             if line.startswith('PIO-COALESCE {')]
    result['stats'] = json.loads(stats[-1][len('PIO-COALESCE '):]) if stats else None
    trace = []
    for line in (directory / 'trace').read_text(errors='replace').splitlines():
        for pattern in STRIP:
            line = pattern.sub('', line)
        trace.append(line)
    result['trace'] = [line for line in trace if not EXCEPTION.match(line)]
    result['exception'] = [line for line in trace if EXCEPTION.match(line)]
    return result


def first_difference(a, b):
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f'line {i + 1}: {x!r} != {y!r}'
    return f'lengths {len(a)} != {len(b)}'


class CoalesceMergedOrder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='pio-coalesce-')
        directory = Path(cls.tmp.name)
        elf = build(directory)
        cls.runs = {name: run(elf, directory / name, options) for name, options in (
            ('off', ''), ('skip', ',pio-coalesce=skip'),
            ('lookahead', ',pio-coalesce=lookahead'),
            ('lookahead-check', ',pio-coalesce=lookahead-check'),
            ('mutant6', ',pio-coalesce=skip,pio-coalesce-mutant=6'))}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_reference_completes(self):
        off = self.runs['off']
        self.assertEqual(off['returncode'], 0, off['log'][-2000:])
        self.assertEqual(off['done'], DONE)
        # Eight SysTick entries; GPIO 5 rises and falls every two rounds,
        # so four PIO0_IRQ_0 entries.
        entries = [off['handlers'][i] for i in range(0, 96, 5)]
        self.assertEqual(entries[:12].count(15), 8, entries)
        self.assertEqual(entries[:12].count(31), 4, entries)
        self.assertEqual(entries[12], 0, entries)
        self.assertTrue(any('memory_region_ops' in line for line in off['trace']))

    def test_skip_matches_reference(self):
        off, skip = self.runs['off'], self.runs['skip']
        self.assertEqual(skip['returncode'], 0, skip['log'][-2000:])
        self.assertNotIn('DIVERGE', skip['log'])
        for key in ('clock', 'done', 'rounds', 'handlers', 'exception'):
            self.assertEqual(skip[key], off[key], key)
        self.assertEqual(skip['trace'], off['trace'],
                         first_difference(off['trace'], skip['trace']))
        stats = skip['stats']
        self.assertIsNotNone(stats, skip['log'][-2000:])
        self.assertEqual(stats['errors'], 0, stats)
        self.assertGreater(stats['skip_armed'], 0, stats)
        self.assertGreater(stats['drains'], 0, stats)
        print(f'skip: {len(off["trace"])} trace lines, clock {off["clock"]}, '
              f'armed {stats["skip_armed"]}, drains {stats["drains"]}', flush=True)

    def test_lookahead_matches_reference(self):
        off = self.runs['off']
        reference = [line for line in off['trace'] if not STEPS.match(line)]
        self.assertTrue(any('rp2350_pio_observe' in line for line in reference))
        for mode in ('lookahead', 'lookahead-check'):
            with self.subTest(mode=mode):
                look = self.runs[mode]
                self.assertEqual(look['returncode'], 0, look['log'][-2000:])
                self.assertNotIn('DIVERGE', look['log'])
                for key in ('clock', 'done', 'rounds', 'handlers', 'exception'):
                    self.assertEqual(look[key], off[key], key)
                trace = [line for line in look['trace'] if not STEPS.match(line)]
                self.assertEqual(trace, reference, first_difference(reference, trace))
                stats = look['stats']
                self.assertEqual(stats['errors'], 0, stats)
                self.assertGreater(stats['drains'], 0, stats)
                self.assertGreater(stats['catchup_skipped'], 0, stats)
                self.assertEqual(stats['checked_cycles'] > 0, mode == 'lookahead-check', stats)

    def test_disabled_drain_is_caught(self):
        off, mutant = self.runs['off'], self.runs['mutant6']
        self.assertNotEqual(mutant['trace'], off['trace'],
                            'mutant 6 left the trace unchanged')


if __name__ == '__main__':
    unittest.main()
