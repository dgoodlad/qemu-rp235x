#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""RP2350 PIO behaviour checked against the datasheet, not against the model.

Each test cites the RP2350 datasheet section and printed page its expected
values come from. Everything runs on the CPU-free rp2350-pio-fixture (three
PIO blocks, cycle by cycle at burst-cycles=1); the fixture records every
pin change with its virtual time.

Usage: QEMU=build/rp2350-runner/qemu-system-arm python3 THIS [-v]
"""
import importlib.util
import os
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('skip', HERE / 'rp2350-pio-skip-test.py')
skip = importlib.util.module_from_spec(spec)
spec.loader.exec_module(skip)

PIO, FIXTURE, sm = skip.PIO, skip.FIXTURE, skip.sm
CLKDIV, EXECCTRL, SHIFTCTRL, ADDR, INSTR, PINCTRL = (
    skip.CLKDIV, skip.EXECCTRL, skip.SHIFTCTRL, skip.ADDR, skip.INSTR, skip.PINCTRL)
P0 = PIO[0]
CTRL, FSTAT, FDEBUG, FLEVEL, TXF0, RXF0 = 0x0, 0x4, 0x8, 0xc, 0x10, 0x20
EXEC_STALLED = 1 << 31
SET_PIN0 = 1 << 26  # PINCTRL: SET_COUNT 1, SET_BASE 0


def run(script, options='', extra=(), burst=1):
    """Run @script on the fixture; return its reads, pin records and log."""
    skip.WORKLOADS['conformance'] = (script, options)
    try:
        return skip.run_fixture('conformance', burst, 'off', list(extra))
    finally:
        del skip.WORKLOADS['conformance']


def pin_changes(records, pin):
    """(virtual ns, level) for every change of @pin, initial level first."""
    changes = []
    for lo, hi, pins, _ in records:
        level = (pins >> pin) & 1
        if not changes or changes[-1][1] != level:
            changes.append((lo | hi << 32, level))
    return changes


class ForcedJump(unittest.TestCase):
    """§11.5.7 (p. 824): a forced instruction executes at once, then the
    machine "continues to execute its current program from the point where
    it left off, unless the written instruction itself manipulated PC"."""

    @staticmethod
    def stalled(q, stall, forced, setup=()):
        # 0: the stalling instruction; 1: jmp 1; 8: set pins,1; 9: jmp 9.
        q.load(0, 0, [stall, 0x0001])
        q.load(0, 8, [0xe001, 0x0009])
        q.w(P0 + sm(0, PINCTRL), SET_PIN0)
        for instruction in setup:
            q.force(0, 0, instruction)
        q.w(P0 + CTRL, 1)
        q.at(1000)
        assert q.r(P0 + sm(0, ADDR)) == 0, 'not stalled at 0'
        q.force(0, 0, forced)
        q.at(2000)
        return q.r(P0 + sm(0, ADDR)), q.r(P0 + sm(0, EXECCTRL)) & EXEC_STALLED

    def check_jump(self, stall, forced, setup=()):
        result = {}

        def script(q):
            result['addr'], result['stalled'] = self.stalled(q, stall, forced, setup)
        records = run(script)['records']
        # The next cycle runs the instruction at the target, 8; then 9 holds.
        self.assertEqual(result, {'addr': 9, 'stalled': 0})
        self.assertEqual(pin_changes(records, 0), [(0, 0), (1010, 1)])

    def test_jump_leaves_stalled_wait(self):
        self.check_jump(0x2085, 0x0008)  # wait 1 gpio5; forced jmp 8

    def test_jump_leaves_stalled_pull(self):
        self.check_jump(0x80a0, 0x0008)  # pull block, TX empty; forced jmp 8

    def test_mov_pc_leaves_stalled_wait(self):
        # MOV PC "causes an unconditional jump" (§11.4.10.2, p. 811).
        self.check_jump(0x2085, 0xa0a2, setup=(0xe048,))  # set y,8; mov pc,y

    def test_untaken_jump_keeps_the_stall(self):
        result = {}

        def script(q):
            # x=1, so jmp !x 8 does not manipulate PC. The WAIT goes on, and
            # completes when GPIO5 rises: then PC advances to 1.
            result['forced'] = self.stalled(q, 0x2085, 0x0028, setup=(0xe021,))
            q.w(FIXTURE, 1 << 5)
            q.at(3000)
            result['released'] = q.r(P0 + sm(0, ADDR))
        run(script)
        self.assertEqual(result, {'forced': (0, 0), 'released': 1})

    @staticmethod
    def side_set_stall(q, forced):
        """Stall on wait 1 gpio5 side 1, drive pin 0 low with a forced
        set pins,0, then force @forced. A side-set is applied when an
        instruction is entered, so pin 0 shows whether the WAIT restarted."""
        q.load(0, 0, [0x3085, 0x0001])  # wait 1 gpio5 side 1; jmp 1
        q.w(P0 + sm(0, PINCTRL), 1 << 29 | SET_PIN0)  # one side-set bit, pin 0
        q.w(P0 + CTRL, 1)
        q.at(1000)
        q.force(0, 0, 0xe000)  # set pins, 0: the stall goes on
        q.at(2000)
        q.force(0, 0, forced)
        q.at(3000)
        return q.r(P0 + sm(0, ADDR))

    def test_non_jump_does_not_restart_the_stall(self):
        result = {}

        def script(q):
            result['addr'] = self.side_set_stall(q, 0xe025)  # set x, 5
        records = run(script)['records']
        self.assertEqual(result, {'addr': 0})
        self.assertEqual(pin_changes(records, 0), [(0, 0), (10, 1), (1000, 0)])

    def test_jump_to_the_stalled_pc_restarts_it(self):
        # A taken JMP manipulates PC even when its target is the same PC.
        result = {}

        def script(q):
            result['addr'] = self.side_set_stall(q, 0x0000)  # jmp 0
        records = run(script)['records']
        self.assertEqual(result, {'addr': 0})
        self.assertEqual(pin_changes(records, 0),
                         [(0, 0), (10, 1), (1000, 0), (2010, 1)])

    def test_jump_abandons_a_pending_autopush(self):
        """An IN stalled on a full RX FIFO waits to autopush (§11.5.4.1,
        p. 819). A forced JMP abandons that IN, so a later IN below the
        threshold just shifts and pushes nothing."""
        result = {}

        def script(q):
            # 0: in x,32 with autopush: four pushes fill RX, the fifth stalls.
            # 8: mov isr,null; set y,7; in y,3; jmp 11
            q.load(0, 0, [0x4020])
            q.load(0, 8, [0xa0c3, 0xe047, 0x4043, 0x000b])
            q.w(P0 + sm(0, EXECCTRL), 0)
            q.w(P0 + sm(0, SHIFTCTRL), 1 << 16)  # AUTOPUSH, threshold 32
            q.force(0, 0, 0xe021)  # set x, 1
            q.w(P0 + CTRL, 1)
            q.at(1000)
            assert q.r(P0 + FDEBUG) & 1, 'not stalled on a full RX FIFO'
            q.force(0, 0, 0x0008)
            q.at(2000)
            result['addr'] = q.r(P0 + sm(0, ADDR))
            result['words'] = [q.r(P0 + RXF0) for _ in range(4)]
            q.at(3000)
            result['level'] = q.r(P0 + FLEVEL) >> 4 & 15
            q.w(P0 + CTRL, 0)
            q.force(0, 0, 0x8020)  # push: the ISR the IN left
            result['isr'] = q.r(P0 + RXF0)
        run(script)
        self.assertEqual(result, {'addr': 11, 'words': [1, 1, 1, 1],
                                  'level': 0, 'isr': 7})

    def test_non_jump_keeps_the_stall(self):
        result = {}

        def script(q):
            result['forced'] = self.stalled(q, 0x2085, 0xe025)  # set x,5
            q.w(FIXTURE, 1 << 5)
            q.at(3000)
            result['released'] = q.r(P0 + sm(0, ADDR))
        run(script)
        self.assertEqual(result, {'forced': (0, 0), 'released': 1})


class Autopull(unittest.TestCase):
    """§11.5.4.2 (p. 820): on every non-OUT cycle, "if osr count >= threshold:
    if tx fifo not empty: osr = pull()". Only MOV to OSR and PULL reset the
    count first; MOV into the OSR "will never be overwritten"."""

    def drained(self, instruction):
        result = {}

        def script(q):
            q.load(0, 0, [instruction])  # wrapped on itself
            q.w(P0 + sm(0, EXECCTRL), 0)
            q.w(P0 + sm(0, SHIFTCTRL), 1 << 17)  # AUTOPULL, threshold 32
            q.w(P0 + TXF0, 0x12345678)
            q.w(P0 + CTRL, 1)
            q.at(1000)
            result['tx'] = q.r(P0 + FLEVEL) & 15
            q.w(P0 + CTRL, 0)
            q.force(0, 0, 0xa027)  # mov x, osr: the OSR now holds
            q.force(0, 0, 0xa0c1)  # mov isr, x
            q.force(0, 0, 0x8020)  # push
            result['osr'] = q.r(P0 + RXF0)
        run(script)
        return result

    def test_mov_cycle_autopulls(self):
        self.assertEqual(self.drained(0xa022), {'tx': 0, 'osr': 0x12345678})  # mov x, y

    def test_push_cycle_autopulls(self):
        # push iffull noblock: the ISR count is below threshold, so it does
        # nothing else, but it is still a non-OUT cycle.
        self.assertEqual(self.drained(0x8040), {'tx': 0, 'osr': 0x12345678})

    def test_mov_to_osr_is_never_overwritten(self):
        # mov osr, null resets the count, so the FIFO word stays queued.
        self.assertEqual(self.drained(0xa0e3), {'tx': 1, 'osr': 0})

    def test_out_refills_on_its_own_cycle(self):
        # An OUT that empties the OSR pulls in the same cycle. The machine's
        # cycles are at 10, 1010, 2010 ns: fill, first OUT, second OUT.
        levels = []

        def script(q):
            q.load(0, 0, [0x6060])  # out null, 32
            q.w(P0 + sm(0, CLKDIV), 100 << 16)
            q.w(P0 + sm(0, EXECCTRL), 0)  # wrapped on itself
            q.w(P0 + sm(0, SHIFTCTRL), 1 << 17)  # AUTOPULL, threshold 32
            for word in range(4):
                q.w(P0 + TXF0, word)
            q.w(P0 + CTRL, 1)
            for ns in (500, 1500, 2500):
                q.at(ns)
                levels.append(q.r(P0 + FLEVEL) & 15)
        run(script)
        self.assertEqual(levels, [3, 2, 1])


class ForcedOut(unittest.TestCase):
    """Measured on an A4 chip (docs/specs/rp2350-measurements.rst): a forced
    OUT that empties the OSR leaves the refill to the state machine's own next
    cycle, even while its program stalls. The datasheet does not say."""

    OUT_NULL = 0x6060  # out null, 32

    @staticmethod
    def level(q):
        return q.r(P0 + FLEVEL) & 15

    def waiting(self, q, queued):
        """Stop in irq wait with word 1 in the OSR and @queued words behind it.
        The machine's cycles are 1000 ns apart, the first at 10 ns."""
        q.load(0, 0, [0xc020])  # irq wait 0
        q.w(P0 + sm(0, CLKDIV), 100 << 16)
        q.w(P0 + sm(0, SHIFTCTRL), 16 << 25 | 1 << 17)  # AUTOPULL, threshold 16
        q.w(P0 + CTRL, 1)
        q.w(P0 + TXF0, 0x10001)
        q.at(2500)
        for n in range(queued):
            q.w(P0 + TXF0, 0x10001 * (n + 2))
        assert self.level(q) == queued, 'word 1 is not in the OSR'

    @staticmethod
    def osr(q):
        """The OSR, or None if its data is spent. Autopull goes off first."""
        q.w(P0 + sm(0, SHIFTCTRL), 16 << 25)
        q.force(0, 0, 0x00e5)  # jmp !osre, 5
        ready = q.r(P0 + sm(0, ADDR)) == 5
        q.force(0, 0, 0xa0c7)  # mov isr, osr
        q.force(0, 0, 0x8000)  # push noblock
        value = q.r(P0 + RXF0)
        return value if ready else None

    def test_refill_waits_for_the_next_cycle(self):
        result = []

        def script(q):
            self.waiting(q, 1)
            q.force(0, 0, self.OUT_NULL)
            result.append((self.level(q), q.r(P0 + FSTAT) >> 24 & 1))
            q.at(2990)
            result.append((self.level(q), q.r(P0 + FSTAT) >> 24 & 1))
            q.at(3030)
            result.append((self.level(q), q.r(P0 + FSTAT) >> 24 & 1))
            result.append(self.osr(q))
        run(script)
        self.assertEqual(result, [(1, 0), (1, 0), (0, 1), 0x20002])

    def test_a_disabled_machine_does_not_refill(self):
        result = []

        def script(q):
            self.waiting(q, 3)
            # Machine 1 loops, so that the block's clock keeps running.
            q.load(0, 1, [0x0001])
            q.force(0, 1, 0x0001)
            q.w(P0 + CTRL, 2)
            q.force(0, 0, self.OUT_NULL)
            q.at(100000)
            result.append(self.level(q))
            q.force(0, 0, self.OUT_NULL)  # finds the OSR empty, so it pulls
            q.at(200000)
            result.append(self.level(q))
            result.append(q.r(P0 + sm(0, EXECCTRL)) & EXEC_STALLED)
            result.append(self.osr(q))
        run(script)
        self.assertEqual(result, [3, 2, 0, None])

    def test_draining_the_fifo_empties_the_osr(self):
        """The Pico SDK's pio_sm_drain_tx_fifo(): force OUTs until FSTAT shows
        an empty FIFO. No word may be left for the program to read."""
        result = []

        def script(q):
            self.waiting(q, 3)
            count, now = 0, 2500
            while not q.r(P0 + FSTAT) >> 24 & 1:
                q.force(0, 0, self.OUT_NULL)
                now += 20
                q.at(now)
                count += 1
                assert count < 20
            result.append(self.osr(q))
        run(script)
        self.assertEqual(result, [None])


class StallFlags(unittest.TestCase):
    """FDEBUG (§11.7, p. 852): TXSTALL is set when a machine "has stalled on
    empty TX FIFO during a blocking PULL, or an OUT with autopull enabled";
    RXSTALL when it "has stalled on full RX FIFO during a blocking PUSH".
    A machine still stalled after software clears the flag stalls again."""

    def recurs(self, program, shiftctrl, bit, clkdiv):
        result = {}

        def script(q):
            q.load(0, 0, [program])
            q.w(P0 + sm(0, EXECCTRL), 0)
            q.w(P0 + sm(0, SHIFTCTRL), shiftctrl)
            q.w(P0 + sm(0, CLKDIV), clkdiv << 16)
            q.w(P0 + CTRL, 1)
            q.at(10000)
            result['first'] = q.r(P0 + FDEBUG) >> bit & 1
            q.w(P0 + FDEBUG, 1 << bit)
            result['cleared'] = q.r(P0 + FDEBUG) >> bit & 1
            q.at(20000)
            result['again'] = q.r(P0 + FDEBUG) >> bit & 1
        run(script)
        self.assertEqual(result, {'first': 1, 'cleared': 0, 'again': 1})

    def test_txstall_on_pull(self):
        for clkdiv in (1, 3, 4, 7):
            with self.subTest(clkdiv=clkdiv):
                self.recurs(0x80a0, 0, 24, clkdiv)  # pull block

    def test_txstall_on_autopull_out(self):
        for clkdiv in (1, 3, 4, 7):
            with self.subTest(clkdiv=clkdiv):
                self.recurs(0x6020, 1 << 17, 24, clkdiv)  # out x, 32

    def test_rxstall_on_autopush_in(self):
        for clkdiv in (1, 3, 4, 7):
            with self.subTest(clkdiv=clkdiv):
                self.recurs(0x4020, 1 << 16, 0, clkdiv)  # in x,32, autopush

    def test_rxstall_on_push(self):
        for clkdiv in (1, 3, 4, 7):
            with self.subTest(clkdiv=clkdiv):
                self.recurs(0x8020, 0, 0, clkdiv)  # push block, fills then stalls


class ReservedEncodings(unittest.TestCase):
    """§11.4 (pp. 804-813) names these encodings Reserved, or their operation
    undefined; it defines no behaviour. The model stalls on them and must say
    so as a guest error, once per entry. Legal neighbours log nothing."""

    RESERVED = {
        0x4081: 'IN source 100',            # §11.4.4.2, p. 805
        0x40a1: 'IN source 101',
        0xa03a: 'MOV operation 11',         # §11.4.10.2, p. 811
        0xa024: 'MOV source 100',
        0xe061: 'SET destination 011',      # §11.4.12.2, p. 813
        0xe0a1: 'SET destination 101',
        0xe0c1: 'SET destination 110',
        0xe0e1: 'SET destination 111',
        0x2064: 'WAIT JMPPIN index 4',      # §11.4.3.2, p. 804
        0x8011: 'MOV to RX, Y-indexed, index 1',      # §11.4.8.2, p. 809
        0x8091: 'MOV from RX, Y-indexed, index 1',    # §11.4.9.2, p. 810
        0x8018: 'MOV to RX without FJOIN_RX_PUT',     # §11.4.8.2, p. 809
        0x8098: 'MOV from RX without FJOIN_RX_GET',   # §11.4.9.2, p. 810
    }
    # in x,1; mov x,!y; set x,1; wait 0 jmppin+3 (pin low); nop
    LEGAL = [0x4021, 0xa02a, 0xe021, 0x2063, 0xa042]

    def test_reserved_encodings_log_and_stall(self):
        result = {}

        def script(q):
            q.w(P0 + sm(0, PINCTRL), 0)
            for instruction in [*self.RESERVED, *self.LEGAL]:
                q.force(0, 0, instruction)
                q.at(q.q.now + 100)  # retries log nothing more
                result[instruction] = q.r(P0 + sm(0, EXECCTRL)) & EXEC_STALLED
                q.force(0, 0, 0xa042)  # a NOP clears a latched stall
        lines = [line for line in run(script, extra=['-d', 'guest_errors'])['log']
                 if 'rp2350-pio:' in line]
        stalled = {i for i, s in result.items() if s}
        self.assertEqual(stalled, set(self.RESERVED))
        logged = [i for i in [*self.RESERVED, *self.LEGAL]
                  if any(f'0x{i:04x}' in line for line in lines)]
        self.assertEqual(logged, list(self.RESERVED), lines)
        self.assertEqual(len(lines), len(self.RESERVED), lines)

    def test_reserved_mov_status_settings_log_and_stall(self):
        """SM0_EXECCTRL (§11.7, p. 856): STATUS_N above the FIFO depth is
        reserved for TXLEVEL and RXLEVEL; STATUS_SEL 3 and IRQ indices 24
        and up have no meaning. mov x, status stalls and logs once there."""
        # (STATUS_SEL, STATUS_N, reserved)
        settings = [(0, 5, True), (0, 4, False), (1, 5, True), (1, 4, False),
                    (2, 24, True), (2, 23, False), (3, 0, True)]
        result = []

        def script(q):
            for sel, n, _ in settings:
                q.w(P0 + sm(0, EXECCTRL), sel << 5 | n)
                q.force(0, 0, 0xa025)  # mov x, status
                q.at(q.q.now + 100)
                result.append(bool(q.r(P0 + sm(0, EXECCTRL)) & EXEC_STALLED))
                q.force(0, 0, 0xa042)
        lines = [line for line in run(script, extra=['-d', 'guest_errors'])['log']
                 if 'rp2350-pio:' in line]
        self.assertEqual(result, [r for _, _, r in settings])
        self.assertEqual(len(lines), sum(r for _, _, r in settings), lines)
        self.assertTrue(all('0xa025' in line for line in lines), lines)


class Backlight(unittest.TestCase):
    """The backlight fade and cutoff programs at 150 MHz.

    Expected waveform by hand from §11.4 (pp. 802-813): each fade period is
    1600 state machine cycles (mov y,isr; 794 compare passes of 2 cycles and
    one nop side 1; mov y,osr; jmp y--; mov osr,rxfifo[0]; out y,16 [1]; then
    5 cycles on every path). GPIO22 rises at the nop side 1 where Y == X and
    falls at mov y,osr side 0, so it is high 2X + 2 cycles. X moves one step
    towards the target per period, through jmp x!=y. At divider 4 + 176/256
    (§11.5.5, p. 821) 1600 cycles are exactly 7500 clk_sys cycles; other
    spans land within one clk_sys cycle of n x 4.6875.

    cutoff runs jmp x-- [5] N + 1 times from the cycle after enable, then
    set pins,0 every cycle; SM3 outranks SM2 on the same pin (§11.5.6.1,
    p. 823), so GPIO22 is low from clk_sys cycle 6(N + 1) + 1 onwards.
    """

    CYCLE = 4.6875

    @staticmethod
    def cycles(ns):
        return ns * 3 // 20  # 150 MHz edges fall at ceil(c * 20 / 3) ns

    def waveform(self, countdown, start, target, until, fade_at=None):
        def script(q):
            q.w(FIXTURE + 0xc, 150000000)
            skip.backlight(q, 0, countdown=countdown, start=start,
                           target=target, dwell=0)
            if fade_at:
                q.at(fade_at)
                skip.backlight_fade(q, 0, dwell=0)
            q.at(until)
        records = run(script)['records']
        return [(self.cycles(ns), level) for ns, level in pin_changes(records, 22)]

    def widths(self, changes):
        """High widths in state machine cycles; check each and the period."""
        rises = [c for c, level in changes if level == 1]
        falls = [c for c, level in changes if level == 0][1:]
        result = []
        for rise, fall in zip(rises, falls):
            n = round((fall - rise) / self.CYCLE)
            self.assertLess(abs(fall - rise - n * self.CYCLE), 1, (rise, fall))
            result.append(n)
        for a, b in zip(falls, falls[1:]):
            self.assertEqual(b - a, 7500)
        return result

    def test_fade_ramps_up_and_holds(self):
        changes = self.waveform(countdown=10**9, start=0, target=3, until=600000)
        self.assertEqual(self.widths(changes)[:7], [2, 4, 6, 8, 8, 8, 8])

    def test_fade_down_ends_low(self):
        changes = self.waveform(countdown=10**9, start=3, target=3, until=1000000,
                                fade_at=200000)
        widths = self.widths(changes)
        held = widths.index(6)
        self.assertGreater(held, 1)
        self.assertEqual(set(widths[:held]), {8})
        self.assertEqual(widths[held:], [6, 4, 2])
        self.assertEqual(changes[-1][1], 0)

    def test_cutoff_holds_low(self):
        # N = 832: cutoff at cycle 4999, inside the first period's high span
        # (X = 400 is high from about cycle 3695 to 7454).
        changes = self.waveform(countdown=832, start=400, target=400, until=200000)
        self.assertEqual([level for _, level in changes], [0, 1, 0])
        self.assertEqual(changes[2][0], 6 * 833 + 1)
        self.assertLess(abs(changes[1][0] - 788 * self.CYCLE), 2)


if __name__ == '__main__':
    unittest.main()
