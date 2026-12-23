#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Differential check of the PIO idle fast path (rp2350-pio-fabric.idle-skip).

Each workload runs on the CPU-free fixture with the fast path off and on, at
burst-cycles 1 (cycle by cycle, the accurate profile), 7 and 256 (quick).
What a device or the CPU can see must not change. With the fast path on and
off at the same burst size, these are identical:

- every edge's change to pins, OE, IRQ flags, FIFO levels, FDEBUG and IRQ
  outputs, and every DREQ offer, tagged with its clock epoch and edge number
  (trace events rp2350_pio_observe and rp2350_pio_offer);
- the registers each workload reads, including the DREQ peer's counters and
  X read through forced instructions;
- the fixture's pin recorder, with its virtual timestamps.

Burst 1 is the cycle-by-cycle reference. Larger bursts are not compared
with it: they already apply MMIO writes up to burst - 1 edges late relative
to the PIO, the quick profile's documented approximation, so their edge
numbers differ with or without the fast path.

skip-backoff=on, which tries the fast path less often while it gains little,
must give the same results too. With the fast path on, a burst of 256 must run
far fewer edges, so the comparison covers skipped spans rather than an unused
fast path.

The machine workloads check the fast profile with the real panel receiver:
the shifter alone, beside a PIO backlight, and beside a machine that
overrides one serial pin must give identical results with the fast path on
and off. IrqDelivery checks fixed IRQ levels at the fixture's IRQ input.

Usage: QEMU=build/rp2350-runner/qemu-system-arm python3 THIS [-v]
"""
import importlib.util
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('transport', HERE / 'rp2350_pio/run.py')
transport = importlib.util.module_from_spec(spec)
spec.loader.exec_module(transport)
spec = importlib.util.spec_from_file_location('host', HERE / 'rp2350_pio/process.py')
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)
QEMU = Path(os.environ.get('QEMU', 'build/qemu-system-arm')).resolve()

PIO = [0x50200000, 0x50300000, 0x50400000]
FIXTURE = 0x10000000
PEER = 0x11000000
CONFIGS = [(1, 'off'), (1, 'on'), (7, 'off'), (7, 'on'), (256, 'off'), (256, 'on')]
EVENT = re.compile(r'rp2350_pio_(observe|offer) (.*)$')
US = 1000
MS = 1000000

# A backlight fade program and an independent cutoff program for one pin,
# assembled at fixed origins with their JMP targets relocated.
FADE, CUT = 12, 29
FADE_CODE = [0xa7e2, 0xb046, 0x00b0, 0xb842, 0x008e, 0xb047, 0x008c, 0x8098,
             0x6150, 0x007b, 0x00b8, 0x020d, 0xa029, 0x005a, 0xa029, 0x034d,
             0x101c]
CUT_CODE = [0x055d, 0xe000]


def sm(n, offset):
    """SMn_CLKDIV, EXECCTRL, SHIFTCTRL, ADDR, INSTR, PINCTRL at 0,4,...,20."""
    return 0xc8 + 0x18 * n + offset


CLKDIV, EXECCTRL, SHIFTCTRL, ADDR, INSTR, PINCTRL = 0, 4, 8, 12, 16, 20


class Session:
    """One workload script: timed writes and recorded reads over qtest."""

    def __init__(self, client):
        self.q = client
        self.reads = []

    def at(self, ns):
        self.q.advance(ns, 0)

    def w(self, address, value):
        self.q.write(address, value)

    def r(self, address):
        value = self.q.read(address)
        self.reads.append((self.q.now, hex(address), value))
        return value

    def force(self, block, n, instruction):
        self.w(PIO[block] + sm(n, INSTR), instruction)

    def load(self, block, origin, code):
        for i, word in enumerate(code):
            self.w(PIO[block] + 0x48 + 4 * (origin + i), word)

    def state(self, block, machines):
        """Read what the CPU can see of a block without changing it."""
        base = PIO[block]
        for offset in (0x0, 0x4, 0x8, 0xc, 0x30, 0x3c, 0x40, 0x16c, 0x178):
            self.r(base + offset)
        for n in machines:
            self.r(base + sm(n, EXECCTRL))
            self.r(base + sm(n, ADDR))

    def peek_x(self, block, n):
        """Forced MOV ISR, X; PUSH; then pop it: X at this edge."""
        self.force(block, n, 0xa0c1)
        self.force(block, n, 0x8020)
        return self.r(PIO[block] + 0x20 + 4 * n)

    def queue_input(self, ns, vector):
        self.w(FIXTURE + 0x80, ns & 0xffffffff)
        self.w(FIXTURE + 0x84, ns >> 32)
        self.w(FIXTURE + 0x88, vector)
        self.w(FIXTURE + 0x8c, 1)

    def queue_clock(self, ns, hz):
        self.w(FIXTURE + 0x58, ns & 0xffffffff)
        self.w(FIXTURE + 0x5c, ns >> 32)
        self.w(FIXTURE + 0x60, hz)
        self.w(FIXTURE + 0x64, 1)


def backlight(q, block, countdown, start, target, dwell):
    """Arm the cutoff, load the fade profile, then enable both machines."""
    base = PIO[block]
    q.load(block, FADE, FADE_CODE)
    q.load(block, CUT, CUT_CODE)
    q.w(base, q.r(base) & ~0xc)
    q.w(base, (q.r(base) & 15) | 0xc << 4 | 0xc << 8)
    # Cutoff countdown.
    q.w(base + sm(3, CLKDIV), 1 << 16)
    q.w(base + sm(3, SHIFTCTRL), 0)
    q.w(base + sm(3, PINCTRL), 1 << 26 | 22 << 5)
    q.w(base + sm(3, EXECCTRL), 30 << 12 | 30 << 7)
    q.force(block, 3, 0xe000)
    q.w(base + 0x1c, countdown)
    q.force(block, 3, 0x80a0)
    q.force(block, 3, 0xa027)
    q.force(block, 3, 0xa0c1)
    q.force(block, 3, 0x8020)
    q.r(base + 0x2c)
    q.force(block, 3, CUT)
    # Fade profile, rising.
    command = dwell << 16 | target
    q.w(base + sm(2, CLKDIV), 0x4b000)
    q.w(base + sm(2, PINCTRL), 2 << 29 | 22 << 10)
    q.w(base + sm(2, SHIFTCTRL), 1 << 14 | 1 << 19)
    q.w(base + sm(2, EXECCTRL), 1 << 30 | (FADE + 14) << 12 | (FADE + 1) << 7)
    q.w(base + 0x128 + 16 * 2, command)
    q.force(block, 2, 0x8098)
    q.force(block, 2, 0xa047)
    for word, then in ((command, [0xa027, FADE, 0x00a0]), (793, [0xa0c7]),
                       (start, [0xa027]), (dwell, [FADE + 1])):
        q.w(base + 0x18, word)
        q.force(block, 2, 0x80a0)
        for instruction in then:
            q.force(block, 2, instruction)
    q.w(base, q.r(base) | 0xc)


def backlight_fade(q, block, dwell):
    """Set a new target of 0 and reverse the fade direction."""
    base = PIO[block]
    q.w(base + 0x128 + 16 * 2, dwell << 16)
    q.w(base + sm(2, EXECCTRL), 1 << 30 | (FADE + 9) << 12 | (FADE + 15) << 7)


def workload_backlight(q):
    """Both backlight programs at 150MHz: ramp up, hold, fade out, cutoff."""
    q.w(FIXTURE + 0xc, 150000000)
    q.w(PIO[0] + 0x170, 0xf00)  # INTE0: TXNFULL of every SM
    backlight(q, 0, countdown=175000, start=0, target=60, dwell=0)
    for t in (500 * US + 3, 1 * MS, 2 * MS + 7, 3 * MS):
        q.at(t)
        q.state(0, (2, 3))
        q.r(PIO[0] + 0x13c)  # FADE's RX storage, no FIFO effect
    q.at(4 * MS + 11)
    q.peek_x(0, 3)
    q.at(5 * MS)
    backlight_fade(q, 0, dwell=0)
    for t in (5 * MS + 333, 6 * MS + 1, 7 * MS + 13, 8 * MS + 5, 9 * MS):
        q.at(t)
        q.state(0, (2, 3))
    q.at(9 * MS + 500 * US)
    q.peek_x(0, 3)
    q.at(10 * MS)
    q.state(0, (2, 3))


def workload_counted_loop(q):
    """JMP X-- self loop at divider 2.5 interrupted by MMIO to its machine."""
    base = PIO[0]
    q.load(0, 0, [0x0540, 0xe001, 0xe000, 0x0003])  # jmp x-- 0 [5]; set; set; jmp 3
    q.w(base + sm(0, CLKDIV), 0x28000)
    q.w(base + sm(0, PINCTRL), 1 << 26 | 4 << 5)
    q.w(base + sm(0, EXECCTRL), 2 << 12)  # wrap 2 -> 0
    q.w(base + 0x170, 0x3)  # INTE0: RXNEMPTY SM0 and SM1
    q.w(base + 0x10, 40000)
    q.force(0, 0, 0x80a0)
    q.force(0, 0, 0xa027)
    # SM1 pushes from inside its loop: jmp x-- 8 [7]; mov isr, osr;
    # push noblock (drops and sets RXSTALL once full); mov x, osr
    q.load(0, 8, [0x0748, 0xa0c7, 0x8000, 0xa027])
    q.w(base + sm(1, EXECCTRL), 11 << 12 | 8 << 7)
    q.w(base + 0x14, 200)
    q.force(0, 1, 0x80a0)
    q.force(0, 1, 0xa027)
    q.force(0, 1, 8)
    q.w(base, 3)
    q.at(100 * US + 3)
    q.peek_x(0, 0)
    q.state(0, (0,))
    q.at(150 * US + 7)
    q.force(0, 0, 0xe03f)  # set x, 31: mid-span counter change
    q.r(base + sm(0, ADDR))
    q.at(200 * US + 1)
    q.state(0, (0,))
    q.w(base + sm(0, EXECCTRL), 0)  # wrap 0 -> 0: fall-out wraps to itself
    q.at(400 * US + 9)
    q.peek_x(0, 0)
    q.w(base + sm(0, EXECCTRL), 2 << 12)
    q.w(base + 0x10, 3)
    q.force(0, 0, 0x80a0)
    q.force(0, 0, 0xa027)
    q.at(410 * US)
    q.state(0, (0, 1))
    q.r(base + 0x24)  # pop one of SM1's words
    q.w(base, 2)  # disable SM0 mid-delay
    q.at(420 * US + 5)
    q.state(0, (0, 1))
    q.r(base + 0x24)
    q.w(base + 0x8, 0xffffffff)  # clear FDEBUG
    q.w(base, 3)
    q.at(430 * US + 3)
    q.force(0, 0, 0x0000)  # forced jmp 0 while in the loop
    q.w(base + 0x10, 7000)
    q.force(0, 0, 0x80a0)
    q.force(0, 0, 0xa027)
    q.at(600 * US)
    q.state(0, (0, 1))
    q.peek_x(0, 0)
    for _ in range(4):
        q.r(base + 0x24)
    q.at(700 * US)
    q.state(0, (0, 1))


def workload_input(q):
    """A machine waits on a pin while others sit in skipped spans."""
    p0, p1 = PIO[:2]
    # PIO0 SM0: wait 1 gpio5; set pins,1; wait 0 gpio5; set pins,0
    q.load(0, 0, [0x2085, 0xe001, 0x2005, 0xe000])
    q.w(p0 + sm(0, PINCTRL), 1 << 26 | 8 << 5)
    q.w(p0 + sm(0, EXECCTRL), 3 << 12)
    # PIO0 SM2: jmp y-- 4 [2] at divider 1.75
    q.load(0, 4, [0x0284])
    q.w(p0 + sm(2, CLKDIV), 0x1c000)
    q.w(p0 + sm(2, EXECCTRL), 4 << 12 | 4 << 7)
    # PIO0 SM3: wait 1 irq 0 (set by PIO1); set pins,1 [3]; set pins,0
    q.load(0, 8, [0x20c0, 0xe301, 0xe000])
    q.w(p0 + sm(3, PINCTRL), 1 << 26 | 9 << 5)
    q.w(p0 + sm(3, EXECCTRL), 10 << 12 | 8 << 7)
    # PIO1 SM0: jmp x-- 0 [7] at divider 3; irq prev 0; mov x, osr
    q.load(1, 0, [0x0740, 0xc008, 0xa027])
    q.w(p1 + sm(0, CLKDIV), 0x30000)
    q.w(p1 + sm(0, EXECCTRL), 2 << 12)
    q.w(p1 + 0x10, 300)
    q.force(1, 0, 0x80a0)
    q.force(1, 0, 0xa027)
    q.w(p0 + 0x14, 50)  # SM2's Y via TX FIFO
    q.force(0, 2, 0x80a0)
    q.force(0, 2, 0xa047)
    q.force(0, 2, 4)
    q.force(0, 3, 8)
    q.w(p0, 0xd)
    q.w(p1, 1)
    def sample_pio2():
        """PIO2 has no enabled machine, so its synchronizer may lag."""
        q.force(2, 0, 0xa0c0)  # mov isr, pins
        q.force(2, 0, 0x8020)  # push
        q.r(PIO[2] + 0x20)
    q.at(20 * US + 3)
    q.w(FIXTURE, 1 << 5)  # between clock steps
    for t in (20 * US + 3, 20 * US + 13, 20 * US + 23, 20 * US + 33):
        q.at(t)
        sample_pio2()
    q.at(40 * US)
    q.state(0, (0, 2, 3))
    q.queue_input(55 * US + 7, 0)  # mid-burst, mid-span
    for t in (55 * US + 14, 55 * US + 24, 55 * US + 34):
        q.at(t)
        sample_pio2()
    q.at(70 * US + 1)
    q.state(0, (0, 2, 3))
    q.queue_input(90 * US + 4, 1 << 5)
    q.at(91 * US)
    q.state(1, (0,))
    q.w(p0 + 0x38, 1 << 5)  # bypass the synchronizer for GPIO5
    q.queue_input(130 * US + 9, 0)
    q.at(200 * US)
    q.state(0, (0, 2, 3))
    q.peek_x(0, 2)


def workload_idle_block_input(q):
    """Input reaches only PIO2, which has no enabled machine, while PIO0
    skips: PIO2's synchronizers must still advance edge by edge."""
    # jmp x-- 0 [5]; set pins,1; set pins,0; mov x, osr
    q.load(0, 0, [0x0540, 0xe001, 0xe000, 0xa027])
    q.w(PIO[0] + sm(0, EXECCTRL), 3 << 12)
    q.w(PIO[0] + 0x10, 150)
    q.force(0, 0, 0x80a0)
    q.force(0, 0, 0xa027)
    q.w(PIO[0], 1)
    for i, (t, vector) in enumerate(((3 * US + 3, 1 << 6), (10 * US + 1, 0),
                                     (17 * US + 7, 1 << 6))):
        q.at(t)
        q.w(FIXTURE, vector)
        for k in range(32):
            q.at(t + 10 * k + 100 * (k // 8) * k)
            q.force(2, i, 0xa0c0)  # mov isr, pins
            q.force(2, i, 0x8020)  # push
            q.r(PIO[2] + 0x20 + 4 * i)


def workload_clock(q):
    """clk_sys changes while machines sit in skipped spans."""
    p0 = PIO[0]
    # jmp x-- 0 [5]; set pins,1; set pins,0; mov x, osr
    q.load(0, 0, [0x0540, 0xe001, 0xe000, 0xa027])
    q.w(p0 + sm(0, PINCTRL), 1 << 26 | 3 << 5)
    q.w(p0 + sm(0, EXECCTRL), 3 << 12)
    # The same at 4 with jmp x-- 4 [7], at divider 2.5
    q.load(0, 4, [0x0764, 0xe001, 0xe000, 0xa027])
    q.w(p0 + sm(1, CLKDIV), 0x28000)
    q.w(p0 + sm(1, PINCTRL), 1 << 26 | 6 << 5)
    q.w(p0 + sm(1, EXECCTRL), 7 << 12 | 4 << 7)
    for n, count in ((0, 300), (1, 70)):
        q.w(p0 + 0x10 + 4 * n, count)
        q.force(0, n, 0x80a0)
        q.force(0, n, 0xa027)
    q.force(0, 1, 4)
    q.w(p0, 3)
    q.queue_clock(37 * US + 3, 133000000)
    q.at(60 * US)
    q.state(0, (0, 1))
    q.w(FIXTURE + 0xc, 75000000)
    q.at(90 * US + 7)
    q.state(0, (0, 1))
    q.queue_clock(120 * US + 1, 150000000)
    q.at(250 * US)
    q.state(0, (0, 1))
    q.peek_x(0, 0)


def workload_shared_pin(q):
    """Two machines drive GPIO7; the higher-numbered one wins each edge."""
    p0 = PIO[0]
    # SM0: set pins,1 [4]; set y,20; jmp y-- 2 [7]; set pins,0 [2]; set y,9;
    # jmp y-- 5 [3]
    q.load(0, 0, [0xe401, 0xe054, 0x0782, 0xe200, 0xe049, 0x0385])
    q.w(p0 + sm(0, PINCTRL), 1 << 26 | 7 << 5)
    q.w(p0 + sm(0, EXECCTRL), 5 << 12)
    # SM1 at divider 1.5: set pins,0; set x,25; jmp x-- 10 [5]; set pins,1;
    # set x,13; jmp x-- 13 [3]
    q.load(0, 8, [0xe000, 0xe039, 0x054a, 0xe001, 0xe02d, 0x034d])
    q.w(p0 + sm(1, CLKDIV), 0x18000)
    q.w(p0 + sm(1, PINCTRL), 1 << 26 | 7 << 5)
    q.w(p0 + sm(1, EXECCTRL), 13 << 12 | 8 << 7)
    # SM2: set pindirs,1 [7]; set x,31; jmp x-- 16 [3]; set pindirs,0 [7]
    # (side-set-free OE on the same pin), then the same loop again.
    q.load(0, 14, [0xe781, 0xe03f, 0x0350, 0xe780, 0xe03f, 0x0353])
    q.w(p0 + sm(2, PINCTRL), 1 << 26 | 7 << 5)
    q.w(p0 + sm(2, EXECCTRL), 19 << 12 | 14 << 7)
    # SM3: jmp 20 side 1 on GPIO7 at divider 64 with optional side-set,
    # so a fixed point re-drives the shared pin.
    q.load(0, 20, [0x1814])
    q.w(p0 + sm(3, CLKDIV), 64 << 16)
    q.w(p0 + sm(3, PINCTRL), 2 << 29 | 7 << 10)
    q.w(p0 + sm(3, EXECCTRL), 1 << 30 | 20 << 12 | 20 << 7)
    for n, origin in ((1, 8), (2, 14), (3, 20)):
        q.force(0, n, origin)
    q.w(p0, 0x7)
    q.at(30 * US + 1)
    q.state(0, (0, 1, 2))
    q.w(p0, 0xf)
    q.at(60 * US + 3)
    q.state(0, (0, 1, 2, 3))
    q.w(p0, 0x3)
    q.at(100 * US)
    q.state(0, (0, 1, 2, 3))


def workload_shifter(q):
    """Panel-style shifter fed by DREQ next to the backlight machines."""
    p0 = PIO[0]
    bank = PEER + 0x100 * 0  # PIO0 SM0 TX
    backlight(q, 0, countdown=30000, start=0, target=20, dwell=0)
    q.load(0, 0, [0x80a0, 0xe027, 0x6001, 0x1042])
    q.w(p0 + sm(0, PINCTRL), 1 << 29 | 1 << 20 | 18 << 10 | 19)
    q.w(p0 + sm(0, EXECCTRL), 3 << 12)
    q.w(p0 + sm(0, SHIFTCTRL), 0)
    q.w(bank + 0x1c, 1)
    q.w(bank + 0x10, 1)  # bind: offers follow FIFO space
    q.w(bank + 0x4, 0)
    q.w(p0, q.r(p0) | 1)

    def transfer(word):
        q.w(bank + 0x8, word)  # token
        q.w(bank + 0xc, 2 << 8)
        q.w(bank + 0x18, word)
        q.w(bank + 0x10, 2)
        if q.r(bank + 0x14):
            q.w(bank + 0x50, 4)
            q.w(bank + 0x10, 3)
            q.w(bank + 0x10, 4)
    for i in range(12):
        q.at(20 * US + 9 * US * i + i)
        for word in range(3):
            transfer((0xa5 ^ (i * 7 + word)) << 24)
        q.r(bank + 0x24)
        q.r(bank + 0x80)
    q.w(bank + 0x1c, 0)  # refusing sink: an offer attempt every edge
    q.at(150 * US + 5)
    q.r(bank + 0x80)
    q.w(bank + 0x1c, 1)
    q.at(400 * US)
    q.state(0, (0, 2, 3))
    for offset in (0x20, 0x24, 0x28, 0x80):
        q.r(bank + offset)


def workload_sticky_sideset(q):
    """OUT_STICKY with side-set on the same pin: the instruction cycle shows
    the side-set level and every delay or divider-gap edge the sticky SET."""
    p0 = PIO[0]
    for n, pin in ((0, 0), (1, 2)):
        q.w(p0 + sm(n, PINCTRL), 1 << 26 | pin << 5)
        q.force(0, n, 0xe001 | (n << 7))  # SM0 pins 1, SM1 pindirs 1
    q.at(100)
    # SM0: set pins,0 side 1 [15], wrapped on itself, divider 1.
    q.load(0, 0, [0xff00])
    q.w(p0 + sm(0, PINCTRL), 1 << 29 | 1 << 26)
    q.w(p0 + sm(0, EXECCTRL), 1 << 17)
    # SM1: set pindirs,0 side 1 [15] with side-set on pindirs, divider 8.5.
    q.load(0, 1, [0xff80])
    q.w(p0 + sm(1, CLKDIV), 0x88000)
    q.w(p0 + sm(1, PINCTRL), 1 << 29 | 1 << 26 | 2 << 10 | 2 << 5)
    q.w(p0 + sm(1, EXECCTRL), 1 << 29 | 1 << 17 | 1 << 12 | 1 << 7)
    for n in (0, 1):
        q.force(0, n, 0x1000 | n)  # jmp n side 1: keep pin 0 and OE 2 high
    # Start SM1 alone: SM0's first pulse is loud and would end the skip
    # before SM1's first set pindirs,0 side 1 is checked while OE 2 is high.
    q.w(p0, 2)
    q.at(300)
    q.w(p0, 3)
    for t in (2 * US + 3, 9 * US + 1, 20 * US):
        q.at(t)
        q.state(0, (0, 1))
    q.w(p0 + sm(0, EXECCTRL), 0)  # sticky off mid-run
    q.at(30 * US + 7)
    q.state(0, (0, 1))
    q.w(p0 + sm(0, EXECCTRL), 1 << 17)
    q.at(40 * US)
    q.state(0, (0, 1))


def sticky_release(q, block):
    """Disabled SM0 holds a sticky request on pin 0 that enabled SM1's
    sticky request outranks, until SM1's own request moves away."""
    base = PIO[block]
    q.w(base + sm(0, PINCTRL), 1 << 26)
    q.w(base + sm(0, EXECCTRL), 1 << 17)
    q.force(block, 0, 0xe000 if block != 1 else 0xe001)
    if block == 0:
        # SM1 switches its request to pindirs.
        q.force(block, 0, 0xe081)  # OE0 = 1 before SM0's sticky pins 0
        q.force(block, 0, 0xe000)
        q.w(base + sm(1, PINCTRL), 1 << 26)
        q.w(base + sm(1, EXECCTRL), 1 << 17 | 1 << 12)
        q.force(block, 1, 0xe001)
        q.load(block, 0, [0xe581, 0xe501])  # set pindirs,1 [5]; set pins,1 [5]
    elif block == 1:
        # SM1 moves its mask to pin 1, then back to pin 0 through OUT.
        q.w(base + sm(1, PINCTRL), 1 << 26 | 1 << 5)
        q.force(block, 1, 0xe001)
        q.force(block, 0, 0xe000)
        q.w(base + sm(1, PINCTRL), 1 << 26 | 1 << 20 | 1 << 5)
        q.w(base + sm(1, EXECCTRL), 1 << 17 | 1 << 12)
        q.w(base + sm(1, SHIFTCTRL), 1 << 19)
        q.w(base + 0x14, 0xffffffff)
        q.force(block, 1, 0x80a0)
        q.force(block, 1, 0x6001)
        q.load(block, 0, [0xe501, 0x6501])  # set pins,1 [5]; out pins,1 [5]
    else:
        # SM1 clears its request through inline OUT enable.
        q.w(base + sm(1, PINCTRL), 1 << 20)
        q.w(base + sm(1, EXECCTRL), 1 << 17 | 1 << 18)
        q.w(base + sm(1, SHIFTCTRL), 1 << 19)
        q.w(base + 0x14, 0x55555555)
        q.force(block, 1, 0x80a0)
        q.force(block, 1, 0x6001)
        q.load(block, 0, [0x6501])  # out pins,1 [5]
    q.force(block, 1, 0)


def workload_sticky_priority(q):
    """Three sticky priority releases, one per block."""
    for block in range(3):
        sticky_release(q, block)
    q.at(100)
    for block in range(3):
        q.w(PIO[block], 2)
    for t in (300, 2 * US + 1, 5 * US):
        q.at(t)
        for block in range(3):
            q.state(block, (0, 1))


def workload_sticky_wait(q):
    """A sticky priority release pulls an open-drain GPIO0 low, which wakes
    a machine stalled on WAIT 0 GPIO0."""
    p0 = PIO[0]
    q.w(p0 + sm(0, PINCTRL), 1 << 26)
    q.force(0, 0, 0xe081)  # OE0 = 1
    q.force(0, 0, 0xe001)  # pin0 = 1: the pull-up keeps GPIO0 high
    q.w(p0 + 0x38, 1)  # bypass the synchronizer for GPIO0
    # SM2: wait 0 gpio0; set pins,1 (GPIO1); jmp 6
    q.load(0, 4, [0x2000, 0xe001, 0x0006])
    q.w(p0 + sm(2, PINCTRL), 1 << 26 | 1 << 5)
    q.w(p0 + sm(2, EXECCTRL), 6 << 12 | 4 << 7)
    q.force(0, 2, 4)
    q.w(p0, 4)
    q.at(100)
    q.w(p0 + sm(0, EXECCTRL), 1 << 17)
    q.force(0, 0, 0xe000)  # SM0 sticky pin0 = 0
    q.w(p0 + sm(1, PINCTRL), 1 << 26)
    q.w(p0 + sm(1, EXECCTRL), 1 << 17 | 1 << 12)
    q.force(0, 1, 0xe001)  # SM1 sticky pin0 = 1 outranks it
    q.load(0, 0, [0xe581, 0x0001])  # set pindirs,1 [5]; jmp 1
    q.force(0, 1, 0)
    q.w(p0, 6)
    for t in (500, 3 * US + 3, 20 * US):
        q.at(t)
        q.state(0, (1, 2))


def counted_neighbour(q, n, count):
    """PIO0 SMn: jmp x-- 0 [5] from @count at divider 2.5, then jmp 1."""
    base = PIO[0]
    q.load(0, 0, [0x0540, 0x0001])
    q.w(base + sm(n, CLKDIV), 0x28000)
    q.w(base + sm(n, EXECCTRL), 1 << 12)
    q.force(0, n, 0xe020 | 31)  # set x, 31, then scale it up below
    q.force(0, n, 0xa041)  # mov y, x
    q.w(base + 0x10 + 4 * n, count)
    q.force(0, n, 0x80a0)  # pull
    q.force(0, n, 0xa027)  # mov x, osr
    q.force(0, n, 0x0000)


def workload_forced_jump(q):
    """§11.5.7 (p. 824): a forced JMP or MOV PC out of a stall leaves it,
    beside a machine in a skipped counted loop."""
    base = PIO[0]
    counted_neighbour(q, 0, 60000)
    # SM1: 8 set pins,1; 9 jmp 9; 12 pull block; 13 wait 1 irq 3
    q.load(0, 8, [0xe001, 0x0009])
    q.load(0, 12, [0x80a0, 0x20c3])
    q.w(base + sm(1, PINCTRL), 1 << 26 | 4 << 5)
    q.force(0, 1, 0xe081)  # pindirs 1
    q.force(0, 1, 0xe028)  # set x, 8
    q.force(0, 1, 0x000c)  # jmp 12: stalls on the empty TX FIFO
    q.w(base, 3)
    q.at(20 * US + 3)
    q.state(0, (0, 1))
    q.force(0, 1, 0x0008)  # jmp 8 out of the PULL stall
    q.at(40 * US + 1)
    q.state(0, (0, 1))
    q.force(0, 1, 0xe000)  # set pins, 0
    q.force(0, 1, 0x000d)  # jmp 13: stalls on IRQ 3
    q.at(60 * US + 7)
    q.state(0, (0, 1))
    q.force(0, 1, 0xa0a1)  # mov pc, x (8) out of the WAIT stall
    q.at(80 * US)
    q.state(0, (0, 1))
    q.force(0, 1, 0xe000)
    q.force(0, 1, 0x000c)
    q.at(90 * US + 5)
    q.force(0, 1, 0x000c)  # jmp to the stalled PC itself still restarts it
    q.at(100 * US)
    q.state(0, (0, 1))
    # A forced JMP abandons an IN stalled on autopush to a full RX FIFO:
    # 16 in x,32 (autopush); 17 mov isr,null; set y,7; in y,3; jmp 20
    q.load(0, 16, [0x4020, 0xa0c3, 0xe047, 0x4043, 0x0014])
    q.w(base, 1)
    q.w(base + sm(1, SHIFTCTRL), 1 << 16)
    q.force(0, 1, 0x0010)
    q.w(base, 3)
    q.at(110 * US + 3)
    q.state(0, (0, 1))
    q.force(0, 1, 0x0011)
    q.at(120 * US + 9)
    q.state(0, (0, 1))
    for _ in range(4):
        q.r(base + 0x24)
    q.at(130 * US)
    q.state(0, (0, 1))
    q.w(base, 1)
    q.force(0, 1, 0x8020)  # push the ISR the last IN left
    q.r(base + 0x24)


def workload_autopull_mov(q):
    """§11.5.4.2 (p. 820): MOV and PUSH cycles refill an empty OSR, beside
    a skipped counted loop."""
    base = PIO[0]
    counted_neighbour(q, 0, 60000)
    # SM1 with autopull at 32 bits: out x,32; push noblock [7]; out y,32;
    # mov isr,y [7]; push noblock; mov isr,x; push noblock [31]; wrap
    q.load(0, 8, [0x6020, 0x8700, 0x6040, 0xa7c2, 0x8000, 0xa0c1, 0x9f00])
    q.w(base + sm(1, SHIFTCTRL), 0xc0000 | 1 << 17)
    q.w(base + sm(1, EXECCTRL), 14 << 12 | 8 << 7)
    q.w(base + sm(1, CLKDIV), 0x30000)
    q.w(base + 0x170, 0x22)  # INTE0: RXNEMPTY and TXNFULL of SM1
    q.force(0, 1, 0x0008)
    q.w(base, 3)
    q.at(5 * US)
    for word in (0x11, 0x22, 0x33, 0x44):
        q.w(base + 0x14, word)
    for t in (5 * US + 13, 6 * US + 1, 8 * US + 7, 20 * US):
        q.at(t)
        q.state(0, (0, 1))
        q.r(base + 0x24)
    q.w(base + 0x14, 0x55)
    q.at(20 * US + 300)
    q.w(base + 0x14, 0x66)
    q.w(base + 0x14, 0x77)
    for t in (21 * US + 3, 30 * US, 60 * US):
        q.at(t)
        q.state(0, (0, 1))
        q.r(base + 0x24)
        q.r(base + 0x24)


def workload_stall_flags(q):
    """§11.7 FDEBUG (p. 852): a FIFO stall sets its flag again after the
    CPU clears it, at dividers 3 and 7, beside a skipped counted loop."""
    base = PIO[0]
    counted_neighbour(q, 0, 60000)
    q.load(0, 8, [0x80a0, 0x8020])  # 8 pull block; 9 push block
    q.w(base + sm(1, CLKDIV), 0x30000)
    q.w(base + sm(1, EXECCTRL), 8 << 12 | 8 << 7)
    q.force(0, 1, 0x0008)
    q.w(base + sm(2, CLKDIV), 0x70000)
    q.w(base + sm(2, EXECCTRL), 9 << 12 | 9 << 7)
    q.force(0, 2, 0x0009)
    q.w(base, 7)
    for t in (10 * US + 1, 20 * US + 5, 30 * US + 2):
        q.at(t)
        q.state(0, (1, 2))
        q.w(base + 0x8, 0x02000004)  # clear TXSTALL SM1, RXSTALL SM2
        q.r(base + 0x8)
        q.at(t + 11)
        q.r(base + 0x8)
        q.at(t + 23)
        q.r(base + 0x8)
    q.w(base + 0x14, 5)  # SM1 pulls once, then stalls again
    q.r(base + 0x20 + 8)  # SM2 pushes once, then stalls again
    q.at(40 * US)
    q.state(0, (1, 2))


def workload_reserved(q):
    """§11.4 (pp. 804-813) reserved encodings stall and log once per entry,
    in memory and forced, beside a skipped counted loop."""
    base = PIO[0]
    counted_neighbour(q, 0, 60000)
    # SM1: IN source 100 (reserved); set pins,1 [3]; set pins,0; wrap
    q.load(0, 8, [0x4081, 0xe301, 0xe000])
    q.w(base + sm(1, EXECCTRL), 10 << 12 | 8 << 7)
    q.w(base + sm(1, PINCTRL), 1 << 26 | 4 << 5)
    q.force(0, 1, 0xe081)
    q.force(0, 1, 0x0008)
    q.w(base, 3)
    for t, ins in ((10 * US, 0xe061), (20 * US + 3, 0xa03a),
                   (30 * US + 7, 0x2064)):
        q.at(t)
        q.force(0, 2, ins)
        q.r(base + sm(2, EXECCTRL))
        q.state(0, (0, 1))
        q.force(0, 1, 0x0009)  # jmp 9 releases SM1's reserved stall
        q.force(0, 2, 0xa042)  # a nop replaces SM2's forced one
        q.r(base + sm(1, ADDR))
    q.at(50 * US)
    q.state(0, (0, 1))


# Workload and extra fixture options.
WORKLOADS = {
    'backlight': (workload_backlight, ''),
    'counted_loop': (workload_counted_loop, ''),
    'input': (workload_input, ',input-pio-mask=5'),
    'idle_block_input': (workload_idle_block_input, ',input-pio-mask=4'),
    'clock': (workload_clock, ''),
    'shared_pin': (workload_shared_pin, ''),
    'shifter': (workload_shifter, ''),
    'sticky_sideset': (workload_sticky_sideset, ''),
    'sticky_priority': (workload_sticky_priority, ''),
    'sticky_wait': (workload_sticky_wait, ',open-drain-mask=1'),
    'forced_jump': (workload_forced_jump, ''),
    'autopull_mov': (workload_autopull_mov, ''),
    'stall_flags': (workload_stall_flags, ''),
    'reserved': (workload_reserved, ''),
}


BACKOFF = ['-global', 'rp2350-pio-fabric.skip-backoff=on']


def spawn(directory, machine, extra):
    endpoint = directory / 'qtest'
    trace = directory / 'trace'
    events = directory / 'events'
    events.write_text('rp2350_pio_observe\nrp2350_pio_offer\nrp2350_pio_edge\n')
    log = (directory / 'log').open('w+')
    process = subprocess.Popen([str(QEMU), '-machine', machine, '-accel', 'qtest',
        '-display', 'none', '-qtest-log', '/dev/null', '-qtest',
        f'unix:{endpoint},server=on,wait=off',
        '-trace', f'events={events},file={trace}'] + extra,
        stdout=log, stderr=log)
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    connection.settimeout(60)
    deadline = time.monotonic() + 10
    while True:
        try:
            connection.connect(str(endpoint))
            break
        except (FileNotFoundError, ConnectionRefusedError):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError('qtest startup failed')
            time.sleep(.01)
    return process, connection, log, trace


def parse_trace(trace):
    events, edges = [], 0
    for line in trace.read_text().splitlines():
        if 'rp2350_pio_edge' in line:
            edges += 1
            continue
        match = EVENT.search(line)
        if match:
            events.append((match[1], match[2]))
    return events, edges


def run_fixture(workload, burst, skip, extra=()):
    script, options = WORKLOADS[workload]
    with tempfile.TemporaryDirectory(prefix='pio-skip-') as directory:
        directory = Path(directory)
        process, connection, log, trace = spawn(directory,
            'rp2350-pio-fixture,pio-count=3' + options,
            ['-global', f'rp2350-pio-fabric.burst-cycles={burst}',
             '-global', f'rp2350-pio-fabric.idle-skip={skip}', *extra])
        try:
            q = Session(transport.QTest(connection))
            script(q)
            records = []
            for i in range(q.q.read(FIXTURE + 20)):
                q.q.write(FIXTURE + 24, i)
                records.append(tuple(q.q.read(FIXTURE + o) for o in (28, 32, 36, 40)))
            overflow = q.q.read(FIXTURE + 44)
            q.q.stream.close()
        finally:
            connection.close()
            receipt = host.finish(process, log)
            log.close()
        if receipt['host_status'] != 'PASS':
            raise RuntimeError(f'{workload} burst={burst} skip={skip}: '
                               f'{str(receipt)[:2000]}')
        events, edges = parse_trace(trace)
        # The log trace backend sends -d output to the trace file too.
        guest_log = [line for line in trace.read_text().splitlines()
                     if 'rp2350_pio_' not in line]
    assert not overflow
    return {'events': events, 'reads': q.reads, 'records': records,
            'edges': edges, 'log': guest_log}


def first_difference(a, b):
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f'item {i}: {x} != {y}'
    return f'lengths {len(a)} != {len(b)}'


class IdleSkipDifferential(unittest.TestCase):
    def check_workload(self, workload):
        runs = {config: run_fixture(workload, *config, ['-d', 'guest_errors'])
                for config in CONFIGS}
        reference = runs[(1, 'off')]
        self.assertTrue(reference['events'], 'workload observed nothing')
        for burst in (1, 7, 256):
            off = runs[(burst, 'off')]
            backoff = run_fixture(workload, burst, 'on', ['-d', 'guest_errors', *BACKOFF])
            for name, on in (('on', runs[(burst, 'on')]), ('backoff', backoff)):
                for key in ('events', 'reads', 'records', 'log'):
                    self.assertEqual(on[key], off[key], f'{workload} burst={burst} {name} '
                                     f'{key}: {first_difference(on[key], off[key])}')
            if burst == 1:  # No attempt can gain enough here, so it must back off.
                self.assertGreater(backoff['edges'], runs[(1, 'on')]['edges'])
        edges = {config: result['edges'] for config, result in runs.items()}
        print(f'{workload}: {len(reference["events"])} events, '
              f'{len(reference["reads"])} reads, edges {edges}', flush=True)
        self.assertLess(4 * edges[(256, 'on')], edges[(256, 'off')],
                        f'{workload}: fast path barely engaged')

    def test_backlight(self):
        self.check_workload('backlight')

    def test_counted_loop_interrupted_by_mmio(self):
        self.check_workload('counted_loop')

    def test_input_mid_skip_releases_waiting_machine(self):
        self.check_workload('input')

    def test_input_to_block_without_enabled_machine(self):
        self.check_workload('idle_block_input')

    def test_clock_rate_change_mid_skip(self):
        self.check_workload('clock')

    def test_two_machines_share_a_pin(self):
        self.check_workload('shared_pin')

    def test_skipped_machines_beside_dreq_fed_shifter(self):
        self.check_workload('shifter')

    def test_sticky_request_beside_side_set(self):
        self.check_workload('sticky_sideset')

    def test_sticky_priority_release(self):
        self.check_workload('sticky_priority')

    def test_sticky_release_wakes_waiting_machine(self):
        self.check_workload('sticky_wait')

    def test_forced_jump_leaves_stall(self):
        self.check_workload('forced_jump')

    def test_autopull_on_mov_and_push(self):
        self.check_workload('autopull_mov')

    def test_stall_flags_set_again(self):
        self.check_workload('stall_flags')

    def test_reserved_encodings_log_once(self):
        self.check_workload('reserved')


class FastProfileShifter(unittest.TestCase):
    """The machine's panel sink: serial fast forward and the fast path."""

    def run_machine(self, skip, peer):
        with tempfile.TemporaryDirectory(prefix='pio-skip-') as directory:
            directory = Path(directory)
            qmp_path = directory / 'qmp'
            process, connection, log, trace = spawn(directory,
                'rp2350,board=touch-lcd-3-5,quick-mode=on,fast-mode=on',
                ['-device', 'rp2350-pio-panel-receiver,id=panel,pads=/machine/pads0',
                 '-global', f'rp2350-pio-fabric.idle-skip={skip}',
                 '-qmp', f'unix:{qmp_path},server=on,wait=off'])
            qmp = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            qmp.settimeout(60)
            qmp.connect(str(qmp_path))
            stream = qmp.makefile('rwb', buffering=0)

            def call(command, **arguments):
                stream.write(json.dumps({'execute': command,
                                         'arguments': arguments}).encode() + b'\n')
                while True:
                    answer = json.loads(stream.readline())
                    if 'return' in answer:
                        return answer['return']
                    if 'error' in answer:
                        raise RuntimeError(answer)
            stream.readline()
            call('qmp_capabilities')
            try:
                q = Session(transport.QTest(connection))
                self.panel_script(q, peer)
                receipt = call('qom-get', path='/machine/peripheral/panel',
                               property='receipt')
                q.q.stream.close()
            finally:
                qmp.close()
                connection.close()
                status = host.finish(process, log)
                log.close()
            # The machine announces its profile; nothing else may be logged.
            banner = ('RP2350 execution-profile=fast-functional security=enforced '
                      'icount-wake=expired')
            self.assertTrue(status['host_status'] == 'PASS' or
                            (status['qemu_log'].splitlines() == [banner] and
                             status['returncode'] == 0), str(status)[:2000])
            events, edges = parse_trace(trace)
        fields = dict(item.split('=', 1) for item in receipt.split())
        return {'events': events, 'reads': q.reads, 'panel': fields, 'edges': edges}

    @staticmethod
    def panel_script(q, peer):
        """Panel bytes on SM0; @peer sets up other machines first."""
        sio = 0xd0000000
        q.w(0x40023000, 0xa40)  # IO, pads and PIO0 out of reset
        for pin in range(18, 24):
            q.w(0x40028004 + 8 * pin, 6 if pin < 20 else 5)
            q.w(0x40038004 + 4 * pin, 0x56)
        q.w(sio + 0x38, 15 << 20)
        q.w(sio + 0x18, 1 << 23)  # GPIO23 high: panel out of reset
        p0 = PIO[0]
        q.w(p0 + sm(0, PINCTRL), 2 << 26 | 18 << 5)
        q.force(0, 0, 0xe083)  # set pindirs,3
        q.at(1000)
        if peer:
            peer(q)
        q.w(p0 + sm(0, PINCTRL), 1 << 29 | 1 << 20 | 18 << 10 | 19)
        q.w(p0 + sm(0, EXECCTRL), 3 << 12)
        q.w(p0 + sm(0, SHIFTCTRL), 0)
        q.load(0, 0, [0x80a0, 0xe027, 0x6001, 0x1042])
        q.w(p0 + 0x10, 0x3a000000)  # COLMOD
        q.w(p0, q.r(p0) | 1)
        for i in range(20):
            q.at(q.q.now + 20 * US + i)
            q.w(p0 + 0x10, ((0x55 + 37 * i) & 0xff) << 24)
            q.state(0, (0, 1, 2, 3))
        q.at(q.q.now + 200 * US)
        q.state(0, (0, 1, 2, 3))

    def check_unchanged(self, peer):
        """Fast path on and off give the same panel bytes, pins and reads."""
        off, on = (self.run_machine(skip, peer) for skip in ('off', 'on'))
        self.assertEqual(on['panel'], off['panel'])
        self.assertEqual(on['reads'], off['reads'],
                         first_difference(on['reads'], off['reads']))
        self.assertEqual(on['events'], off['events'],
                         first_difference(on['events'], off['events']))
        print(f'{self.id()}: {off["panel"]}', flush=True)
        return off['panel']

    def test_shifter_alone_is_unchanged(self):
        panel = self.check_unchanged(None)
        self.assertGreater(int(panel['fast_bits']), 100)
        self.assertEqual(int(panel['edges']), 21 * 8)  # bits decoded

    def test_shifter_beside_backlight_is_unchanged(self):
        # Another enabled machine keeps fast forward off, with or without skip.
        panel = self.check_unchanged(lambda q: backlight(
            q, 0, countdown=40000, start=0, target=30, dwell=0))
        self.assertEqual(int(panel['fast_bits']), 0)
        self.assertEqual(int(panel['edges']), 21 * 8)

    @staticmethod
    def pin_peer(instruction, pin):
        """SM1 wraps one SET on a serial pin, outranking SM0 on every edge."""
        def setup(q):
            q.load(0, 4, [instruction])
            q.w(PIO[0] + sm(1, PINCTRL), 1 << 26 | pin << 5)
            q.w(PIO[0] + sm(1, EXECCTRL), 4 << 12 | 4 << 7)
            q.force(0, 1, 4)
            q.w(PIO[0], 2)
            q.at(2000)
        return setup

    def test_peer_holding_clock_high_is_unchanged(self):
        # Quiet against retained pins, yet it masks every
        # falling SCL edge. Fast forward used to decode bits it never sent.
        panel = self.check_unchanged(self.pin_peer(0xe001, 18))
        self.assertEqual(int(panel['fast_bits']), 0)

    def test_peer_holding_data_low_is_unchanged(self):
        # This used to abort QEMU in pio_serial_fast_forward.
        panel = self.check_unchanged(self.pin_peer(0xe000, 19))
        self.assertEqual(int(panel['fast_bits']), 0)


class IrqDelivery(unittest.TestCase):
    """Assertion and deassertion as the fixture's IRQ input receives them."""

    # Virtual ns of the rise (RX not empty after the first loop) and the fall
    # (IRQ flag 0 cleared after the second) per burst. Burst 1 by hand: 101
    # passes of JMP X-- [7] are cycles 1-808, the PUSH cycle 809; 61 passes
    # of JMP Y-- [7] are cycles 810-1297, the IRQ CLEAR cycle 1298. Larger
    # bursts run up to burst - 1 cycles ahead, as the quick profile does.
    TRANSITIONS = {1: (8090, 12980), 7: (8060, 12960), 256: (7690, 12810)}

    @staticmethod
    def mmio_script(q):
        p0, irq = PIO[0], FIXTURE + 0x44
        q.r(irq)
        q.w(p0 + 0x170, 1)  # INTE0: RXNEMPTY SM0
        q.r(irq)
        q.force(0, 0, 0x8020)  # push: RX not empty
        q.r(irq)
        q.r(p0 + 0x20)  # pop
        q.r(irq)
        q.w(p0 + 0x180, 1)  # INTF1
        q.r(irq)
        q.w(p0 + 0x180, 0)
        q.r(irq)

    @classmethod
    def script(cls, q, burst):
        p0, irq = PIO[0], FIXTURE + 0x44
        cls.mmio_script(q)
        # jmp x-- 0 [7]; push noblock; jmp y-- 2 [7]; irq clear 0; jmp 4
        q.load(0, 0, [0x0740, 0x8000, 0x0782, 0xc040, 0x0004])
        q.w(p0 + 0x170, 1 << 8)  # INTE0: IRQ flag 0
        q.w(p0 + 0x17c, 1)  # INTE1: RXNEMPTY SM0
        for word, instruction in ((100, 0xa027), (60, 0xa047)):
            q.w(p0 + 0x10, word)
            q.force(0, 0, 0x80a0)
            q.force(0, 0, instruction)
        q.force(0, 1, 0xc000)  # irq set 0
        q.r(irq)
        q.w(p0, 1)
        for t in cls.TRANSITIONS[burst]:
            q.at(t - 1)
            q.r(irq)
            q.at(t)
            q.r(irq)
        q.at(20 * US)
        q.r(irq)

    def test_receiver_sees_each_level_change(self):
        expected = [0, 0, 1, 0, 2, 0, 1, 1, 3, 3, 2, 2]
        for burst in (1, 7, 256):
            edges, events = {}, {}
            for skip in ('off', 'on'):
                with self.subTest(burst=burst, skip=skip):
                    WORKLOADS['irq'] = (lambda q: self.script(q, burst), '')
                    try:
                        result = run_fixture('irq', burst, skip)
                    finally:
                        del WORKLOADS['irq']
                    levels = [value for _, address, value in result['reads']
                              if address == hex(FIXTURE + 0x44)]
                    self.assertEqual(levels, expected)
                    edges[skip] = result['edges']
                    events[skip] = result['events']
            # Bursts hide a one-cycle slip from the timed samples; the
            # edge-tagged observations do not.
            self.assertEqual(events['on'], events['off'],
                             first_difference(events['on'], events['off']))
            # Both transitions come out of skipped spans.
            self.assertLess(100 * edges['on'], edges['off'], edges)


if __name__ == '__main__':
    unittest.main()
