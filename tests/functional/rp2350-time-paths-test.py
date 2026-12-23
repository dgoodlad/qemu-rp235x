#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Every way of advancing guest time must give the guest the same results.

rp2350-time-paths-guest.S sleeps and spins between TIMER0 alarms while PIO
programs run free, and logs the timer, the SysTick phase, its wait loop's
pass count and PIO state after every wake. Each pattern below runs on the
accurate rp2350 machine once per arm:

  stock        QEMU's main-loop idle warp, every list notified, one PIO
               deadline per clk_sys cycle
  stock+batch  stock with pio-coalesce=skip
  warp         idle-warp=on,icount-wake=main-expired
  warp+batch   both
  stock+look, warp+look
               pio-coalesce=lookahead instead, which finds the same batches
               but runs quiet stretches in one step
  warp+check   pio-coalesce=lookahead-check, which also replays every skipped
               cycle and stops QEMU on a difference

All must leave the same log and reach every pause-at-ns stop at the
same virtual time. The warp arms must warp when the pattern sleeps, and the
batch arms must batch when core 1 is powered off and a PIO program runs.

Compare in that order. stock+batch against warp shares no acceleration, so
it checks each against the other. warp+batch has both, so check it against
warp, which has no batching: test_batching_bug_needs_an_unbatched_side
shows a batching bug that stock+batch and warp+batch reproduce identically.

Controls show the comparison can fail. Each changes one thing and must be
reported as a difference: one more guest instruction after a wake (the
SysTick word), another starting count (the timer word), another PIO divider
(the PIO word), a stop one instruction later (the stop clocks) and the
batching bug above (the pass-count word). A second batching bug must stop
QEMU. A third makes the one-step skip lose pin changes, so skipped cycles did
matter: under lookahead QEMU runs on and the log must differ, and
lookahead-check must stop QEMU. pio-coalesce=skip does not use that step.

Quick mode reaches different results by design, so quick with
pio-skip-backoff=on is compared with quick alone.

What this cannot see. Six warp bugs were seeded in a scratch build, never
committed. Three change the log: every wake one instruction late, a woken
core starting one deadline late, and an idle jump longer than 100 us
overshooting by one instruction (only without PIO). Three do not: one idle
jump in 4096 overshooting by 8 ns in mid-sleep, a warp that ignores a
pending stop or reset, and notifying only timer lists with an expired
timer. The last needs two running cores; this guest runs one. The camera,
panel and I2C models are not exercised, and qtest never warps
(icount_idle_warp), so only guest runs reach this code.

Stock without pinning is several times slower, so each QEMU is pinned to
one host CPU. Needs arm-none-eabi-gcc and taskset on PATH. Usage:
QEMU=build/rp2350-runner/qemu-system-arm python3 THIS [-v]
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
QEMU = Path(os.environ.get('QEMU', 'build/qemu-system-arm')).resolve()
KNOBS = dict(MODE=0, PIO=3, DIV=0x10000, CORE1=0, WORK=0, TOUCH=0, PIOW=0,
             BASE_US=100, SPREAD_US=400, NUDGE=0, T0_START=0)
WARP = ',idle-warp=on,icount-wake=main-expired'
BATCH = ',pio-coalesce=skip'
LOOK = ',pio-coalesce=lookahead'
CHECK = ',pio-coalesce=lookahead-check'
ARMS = {'stock': '', 'stock+batch': BATCH, 'warp': WARP, 'warp+batch': WARP + BATCH,
        'stock+look': LOOK, 'warp+look': WARP + LOOK, 'warp+check': WARP + CHECK}
QUICK = {'quick': ',quick-mode=on', 'quick+backoff': ',quick-mode=on,pio-skip-backoff=on'}
US = 1000
# name: (knobs, stop times in guest us, sleeps, batches). The crystal's
# startup delay takes the first millisecond.
PATTERNS = {
    'sleep': ({}, [6000], True, True),
    'spin': (dict(MODE=1), [6000], False, True),
    'work-then-sleep': (dict(WORK=8000, DIV=0x54000), [6000], True, True),
    'spin-on-pio-registers': (dict(MODE=1, TOUCH=2, PIOW=1, BASE_US=50, SPREAD_US=200),
                              [5000], False, True),
    'spin-on-timer-register': (dict(MODE=1, TOUCH=1), [6000], False, True),
    'short-sleeps-with-stops': (dict(BASE_US=20, SPREAD_US=60),
                                list(range(1500, 5001, 50)), True, True),
    'long-sleeps-without-pio': (dict(PIO=0, BASE_US=2000, SPREAD_US=3000), [60000], True, False),
    'core-1-asleep': (dict(CORE1=1), [5000], True, False),
    'dma-fed-pio': (dict(PIO=7, BASE_US=20, SPREAD_US=60), [5000], True, True),
    'spin-beside-dma-fed-pio': (dict(PIO=7, MODE=1, TOUCH=2, PIOW=1, BASE_US=20, SPREAD_US=60),
                                [4000], False, True),
    # Batches of two cycles, then none: lookahead stops trying for a while.
    'pin-change-every-other-cycle': (dict(DELAY=1), [4000], True, True),
    'pin-change-every-cycle': (dict(PIO=1, DELAY=0), [4000], True, None),
}
BUSY = 'spin-on-pio-registers'
QUIET = 'long-sleeps-without-pio'
# Host seconds one QEMU may take. A stock arm needs about ten on a CPU of
# its own, and about a minute when every arm shares one busy CPU.
LIMIT = 600


def build(directory, knobs):
    gcc = shutil.which('arm-none-eabi-gcc')
    if not gcc:
        raise RuntimeError('arm-none-eabi-gcc is not on PATH')
    knobs = dict(KNOBS, **knobs)
    elf = directory / ('guest-' + '-'.join(str(v) for v in knobs.values()) + '.elf')
    if not elf.exists():
        subprocess.run([gcc, '-x', 'assembler-with-cpp', '-mcpu=cortex-m33', '-mthumb',
                        '-nostdlib', '-Wl,-Ttext=0x20000080',
                        '-Wl,--section-start=.vectors=0x20000000',
                        '-Wl,-e,Reset_Handler', '-Wl,--build-id=none',
                        *[f'-D{name}={value}' for name, value in knobs.items()],
                        str(HERE / 'rp2350-time-paths-guest.S'), '-o', str(elf)],
                       check=True)
    return elf


class QMP:
    def __init__(self, path, process):
        deadline = time.monotonic() + 10
        while True:
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                self.sock.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                self.sock.close()
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('QMP startup failed')
                time.sleep(.01)
        self.deadline = time.monotonic() + LIMIT
        self.stream = self.sock.makefile('rwb', buffering=0)
        self.stream.readline()
        self.events = []
        self.cmd('qmp_capabilities')

    def read(self):
        # One deadline for the whole run; a timeout raises OSError.
        self.sock.settimeout(max(1, self.deadline - time.monotonic()))
        line = self.stream.readline()
        if not line:
            raise RuntimeError('QEMU closed QMP')
        return json.loads(line)

    def cmd(self, command, **arguments):
        self.stream.write(json.dumps({'execute': command,
                                      'arguments': arguments}).encode() + b'\n')
        while True:
            answer = self.read()
            if 'return' in answer:
                return answer['return']
            if 'error' in answer:
                raise RuntimeError(answer)
            self.events.append(answer.get('event'))

    def run_to(self, ns):
        """Continue to a guest time and return the clock the stop landed on."""
        self.cmd('qom-set', path='/machine', property='pause-at-ns', value=ns)
        self.events.clear()
        self.cmd('cont')
        while 'STOP' not in self.events:
            self.events.append(self.read().get('event'))
        return self.cmd('qom-get', path='/machine', property='virtual-clock-ns')


def run(elf, directory, options, stops, cpu):
    """Run the guest to each stop (ns); return its log, the stop clocks and QEMU's counters."""
    directory.mkdir()
    log = (directory / 'log').open('w+')
    process = subprocess.Popen(
        ['taskset', '-c', str(cpu), str(QEMU), '-M', 'rp2350' + options,
         '-kernel', str(elf), '-display', 'none', '-serial', 'none', '-monitor', 'none',
         '-accel', 'tcg,thread=single', '-icount', 'shift=3,sleep=off', '-S',
         '-qmp', f'unix:{directory / "qmp"},server=on,wait=off',
         '-run-with', 'exit-with-parent=on'],
        stdout=log, stderr=log)
    result = {'options': options, 'memory': None, 'clocks': []}
    qmp = None
    try:
        qmp = QMP(directory / 'qmp', process)
        for stop in stops:
            result['clocks'].append(qmp.run_to(stop))
        qmp.cmd('pmemsave', val=0x20010000, size=0x10000, filename=str(directory / 'ram'))
        result['memory'] = (directory / 'ram').read_bytes()
        qmp.cmd('quit')
        process.wait(30)
    except (RuntimeError, OSError) as error:
        result['error'] = repr(error)
    finally:
        if qmp:
            qmp.sock.close()
        if process.poll() is None:
            process.kill()
        process.wait()
        log.seek(0)
        result['log'] = log.read()
        log.close()
    result['returncode'] = process.returncode
    for line in result['log'].splitlines():
        for name in ('IDLE-WARP', 'PIO-COALESCE'):
            if line.startswith(name + ' {'):
                result[name] = json.loads(line[len(name) + 1:])
    return result


def rounds(result):
    """Complete log records: four words each, the first never zero."""
    memory = result['memory']
    return next((i for i in range(0, 0x8000, 16) if not any(memory[i:i + 16])), 0x8000) // 16


def words(result, index, chosen):
    """Each record's word at index when chosen, else its other three words."""
    memory = result['memory']
    return [memory[i:i + 4] for i in range(0, 0x8000, 4) if (i % 16 == index * 4) == chosen]


def first_difference(a, b):
    if a['clocks'] != b['clocks']:
        return f'stop clocks {a["clocks"]} != {b["clocks"]}'
    x, y = a['memory'], b['memory']
    at = next((i for i in range(0, len(x), 4) if x[i:i + 4] != y[i:i + 4]), None)
    if at is None:
        return None
    words = [int.from_bytes(m[at:at + 4], 'little') for m in (x, y)]
    return f'record {at // 16} word {at % 16 // 4}: {words[0]:#x} != {words[1]:#x}'


class TimePaths(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='time-paths-')
        directory = Path(cls.tmp.name)
        jobs = [(pattern, arm, knobs, options, [stop * US for stop in stops])
                for pattern, (knobs, stops, _, _) in PATTERNS.items()
                for arm, options in (ARMS | QUICK).items()]
        # Controls. Each changes one thing the comparison must notice: one
        # more guest instruction after each wake, another starting count in
        # TIMER0, a stop one instruction later, a PIO program at another
        # clock divider, and seeded batching bugs on both batch arms.
        quiet, busy = ([stop * US for stop in PATTERNS[name][1]] for name in (QUIET, BUSY))
        jobs.append((QUIET, 'nudged', dict(PATTERNS[QUIET][0], NUDGE=1), '', quiet))
        jobs.append((QUIET, 'other count', dict(PATTERNS[QUIET][0], T0_START=0x10000), '', quiet))
        jobs.append((QUIET, 'later stop', PATTERNS[QUIET][0], '', quiet[:-1] + [quiet[-1] + 8]))
        jobs.append(('sleep', 'other divider', dict(PATTERNS['sleep'][0], DIV=0x18000),
                     WARP + BATCH, [stop * US for stop in PATTERNS['sleep'][1]]))
        jobs += [(BUSY, f'{arm} mutant {mutant}', PATTERNS[BUSY][0],
                  f'{ARMS[arm]},pio-coalesce-mutant={mutant}', busy)
                 for arm in ('stock+batch', 'warp+batch', 'warp+look')
                 for mutant in (3, 11)]
        jobs += [(BUSY, f'{arm} mutant 12', PATTERNS[BUSY][0],
                  f'{ARMS[arm]},pio-coalesce-mutant=12', busy)
                 for arm in ('warp+batch', 'warp+look', 'warp+check')]
        cpus = sorted(os.sched_getaffinity(0))
        free = list(cpus)

        def job(spec):
            pattern, arm, knobs, options, stops = spec
            cpu = free.pop()
            try:
                return (pattern, arm), run(build(directory, knobs), directory / f'{pattern} {arm}',
                                           options, stops, cpu)
            finally:
                free.append(cpu)

        # Slowest first, so the stock arms overlap.
        jobs.sort(key=lambda spec: spec[3] != '')
        for spec in jobs:
            build(directory, spec[2])
        with ThreadPoolExecutor(len(cpus)) as pool:
            cls.runs = dict(pool.map(job, jobs))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_arm_matches_stock(self):
        for pattern, (_, stops, _, _) in PATTERNS.items():
            stock = self.runs[pattern, 'stock']
            for arm in ARMS:
                with self.subTest(pattern=pattern, arm=arm):
                    result = self.runs[pattern, arm]
                    self.assertNotIn('error', result, result['log'][-2000:])
                    self.assertEqual(result['returncode'], 0, result['log'][-2000:])
                    self.assertNotIn('DIVERGE', result['log'])
                    status = int.from_bytes(result['memory'][0xfff0:0xfff4], 'little')
                    self.assertEqual(status, 0, 'the guest took a fault')
                    self.assertGreaterEqual(rounds(result), 8)
                    self.assertIsNone(first_difference(stock, result))
            print(f'{pattern}: {rounds(stock)} wakes, {len(stops)} stops, '
                  f'clock {stock["clocks"][-1]}', flush=True)

    def test_accelerations_ran(self):
        for pattern, (_, _, sleeps, batches) in PATTERNS.items():
            for arm, options in ARMS.items():
                with self.subTest(pattern=pattern, arm=arm):
                    result = self.runs[pattern, arm]
                    warp, batch = result.get('IDLE-WARP'), result.get('PIO-COALESCE')
                    if WARP in options:
                        self.assertTrue(warp and warp['effective'], result['log'][-2000:])
                        if sleeps:
                            self.assertGreater(warp['warps'], 0, warp)
                            self.assertGreater(warp['warped_ns'], 0, warp)
                        else:
                            # Only the setup's wait for the PLL sleeps.
                            self.assertLess(warp['warped_ns'], 100 * US, warp)
                    else:
                        self.assertIsNone(warp)
                    if 'pio-coalesce' in options:
                        self.assertIsNotNone(batch, result['log'][-2000:])
                        self.assertEqual(batch['errors'], 0, batch)
                        self.assertEqual(batch['mode'], options.split('pio-coalesce=')[1])
                        skipped = batch['predict_skipped'], batch['catchup_skipped']
                        if batches and LOOK in options:
                            self.assertGreater(min(skipped), 0, batch)
                        elif BATCH in options:
                            self.assertEqual(max(skipped), 0, batch)
                        # Every predicted and every skipped cycle was replayed, or none was.
                        self.assertEqual(batch['checked_cycles'],
                                         sum(skipped) + batch['scratch_cycles']
                                         if CHECK in options else 0, batch)
                        if batches is None:
                            continue
                        if batches:
                            self.assertGreater(batch['skip_armed'], 0, batch)
                        else:
                            # No PIO program, or core 1 is not powered off.
                            self.assertEqual(batch['skip_armed'], 0, batch)
                    else:
                        self.assertIsNone(batch)

    def test_log_resolves_one_instruction(self):
        """A wake handled one instruction later must change the log."""
        stock, nudged = self.runs[QUIET, 'stock'], self.runs[QUIET, 'nudged']
        self.assertNotIn('error', nudged, nudged['log'][-2000:])
        self.assertGreaterEqual(rounds(nudged), 8)
        self.assertEqual(nudged['clocks'], stock['clocks'])
        self.assertIsNotNone(first_difference(stock, nudged))

    def test_timer_word_is_compared(self):
        """Another starting count changes only the timer word, and must be a difference."""
        stock, other = self.runs[QUIET, 'stock'], self.runs[QUIET, 'other count']
        self.assertNotIn('error', other, other['log'][-2000:])
        self.assertEqual(other['clocks'], stock['clocks'])
        self.assertEqual(words(other, 0, False), words(stock, 0, False))
        self.assertNotEqual(words(other, 0, True), words(stock, 0, True))
        self.assertIsNotNone(first_difference(stock, other))

    def test_stop_clocks_are_compared(self):
        """A stop one instruction later, with the same log, must be a difference."""
        stock, later = self.runs[QUIET, 'stock'], self.runs[QUIET, 'later stop']
        self.assertNotIn('error', later, later['log'][-2000:])
        self.assertEqual(later['memory'], stock['memory'])
        self.assertEqual(later['clocks'][-1], stock['clocks'][-1] + 8)
        self.assertIsNotNone(first_difference(stock, later))

    def test_pio_state_is_compared(self):
        """Another SM0 divider changes only the PIO word, and must be a difference."""
        usual, other = self.runs['sleep', 'warp+batch'], self.runs['sleep', 'other divider']
        self.assertNotIn('error', other, other['log'][-2000:])
        self.assertEqual(other['clocks'], usual['clocks'])
        self.assertEqual(words(other, 3, False), words(usual, 3, False))
        self.assertNotEqual(words(other, 3, True), words(usual, 3, True))
        self.assertIsNotNone(first_difference(usual, other))

    def test_batching_bug_needs_an_unbatched_side(self):
        """Mutant 11 misjudges a PIO cycle due one instruction before an access."""
        stock = self.runs[BUSY, 'stock']
        bugged = [self.runs[BUSY, f'{arm} mutant 11'] for arm in ('stock+batch', 'warp+batch')]
        for result in bugged:
            self.assertNotIn('error', result, result['log'][-2000:])
            difference = first_difference(stock, result)
            self.assertIsNotNone(difference, 'the seeded batching bug left the log unchanged')
        same = first_difference(*bugged) is None
        print(f'mutant 11: {difference}; the two batch arms '
              f'{"agree with each other" if same else "also differ from each other"}', flush=True)

    def test_batching_guard_stops_qemu(self):
        """Mutant 3 treats pin changes as silent; QEMU must stop before deferring one."""
        for arm in ('stock+batch', 'warp+batch', 'warp+look'):
            with self.subTest(arm=arm):
                result = self.runs[BUSY, f'{arm} mutant 3']
                self.assertEqual(result['returncode'], 3, result['log'][-2000:])
                self.assertIn('PIO-COALESCE-DIVERGE', result['log'])

    def test_skipped_cycles_that_mattered(self):
        """Mutant 12 makes the one-step skip lose pin changes.

        Lookahead has no stop for it, so the log must show it. The check must
        stop QEMU, and skip, which runs each cycle, must not be affected.
        """
        stock = self.runs[BUSY, 'stock']
        look = self.runs[BUSY, 'warp+look mutant 12']
        self.assertNotIn('error', look, look['log'][-2000:])
        difference = first_difference(stock, look)
        self.assertIsNotNone(difference, 'lost pin changes left the log unchanged')
        print(f'mutant 12: {difference}', flush=True)
        check = self.runs[BUSY, 'warp+check mutant 12']
        self.assertEqual(check['returncode'], 3, check['log'][-2000:])
        self.assertIn('PIO-COALESCE-DIVERGE check-', check['log'])
        self.assertIsNone(first_difference(stock, self.runs[BUSY, 'warp+batch mutant 12']))

    def test_quick_backoff_matches_quick(self):
        for pattern in PATTERNS:
            with self.subTest(pattern=pattern):
                quick, backoff = (self.runs[pattern, arm] for arm in QUICK)
                for result in (quick, backoff):
                    self.assertNotIn('error', result, result['log'][-2000:])
                    self.assertGreaterEqual(rounds(result), 8)
                self.assertIn('pio-skip-backoff=on', backoff['log'])
                self.assertIsNone(first_difference(quick, backoff))


if __name__ == '__main__':
    unittest.main()
