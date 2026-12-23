#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Every GPIO coprocessor write and OUT/OE read, from Secure and Non-secure code.

The expected values follow the "Equivalent to" columns of the RP2350
datasheet's Tables 109 to 113 (3.6.1, pp96-99), not the emulator.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from run import HERE, qmp_command, require, sha
from test_scr_storage import target

ALL = 0xffffffffffffffff
PINS = 0xff00ffffffffffff  # GPIO0-47, and the USB and QSPI pins.
OUT, OE = 0x3c00a5c30d0f3c5a, 0xc2005a9633cc5566
NSMASK = 0x5500f00f0fff00f0
A, B = 0x80f01248, 0x40c08421
NOCP, UNDEFINSTR = 1 << 19, 1 << 16


def apply(old, op, data):
    return {'put': data, 'xor': old ^ data, 'set': old | data, 'clr': old & ~data}[op] & ALL


def forms():
    """(instruction, Rt, Rt2, register, operation, data, bits it may change)"""
    for reg, c in (('out', 0), ('oe', 4)):
        for n, op in enumerate(('put', 'xor', 'set', 'clr')):
            yield f'mcr p0, #{n}, r0, c0, c{c}', A, B, reg, op, A, 0xffffffff
            yield f'mcr p0, #{n}, r0, c0, c{c + 1}', A, B, reg, op, A << 32, 0xffffffff << 32
            yield f'mcrr p0, #{n}, r0, r1, c{c}', A, B, reg, op, A | B << 32, ALL
            for index in (0, 1):
                yield (f'mcrr p0, #{8 + n}, r0, r1, c{c}', A, index, reg, op,
                       A << 32 * index, 0xffffffff << 32 * index)
        # Pin 50 does not exist.
        for pin in (3, 4, 25, 31, 32, 37, 47, 50, 63):
            bit = 1 << pin
            for n, op in ((5, 'xor'), (6, 'set'), (7, 'clr')):
                yield f'mcr p0, #{n}, r0, c0, c{c}', pin, B, reg, op, bit, bit
            for value in (0, 1, 2, 0xffffffff):
                on = value & 1
                yield (f'mcrr p0, #4, r0, r1, c{c}', pin, value, reg,
                       'set' if on else 'clr', bit, bit)
                for n, op in ((5, 'xor'), (6, 'set'), (7, 'clr')):
                    yield f'mcrr p0, #{n}, r0, r1, c{c}', pin, value, reg, op, bit * on, bit
        # The datasheet does not say what these do. The model ignores them.
        yield f'mcr p0, #6, r0, c0, c{c}', 64, B, reg, 'set', 0, 0
        yield f'mcrr p0, #8, r0, r1, c{c}', A, 2, reg, 'put', 0, 0


RESERVED = [
    'mcr p0, #4, r0, c0, c0', 'mcr p0, #5, r0, c0, c1', 'mcr p0, #0, r0, c0, c2',
    'mcr p0, #0, r0, c0, c8', 'mcr p0, #0, r0, c1, c0', 'mcr p0, #0, r0, c0, c0, #1',
    'mcr2 p0, #0, r0, c0, c0', 'mcrr p0, #12, r0, r1, c0', 'mcrr p0, #0, r0, r1, c1',
    'mcrr p0, #0, r0, r1, c8', 'mrc p0, #1, r0, c0, c0', 'mrc p0, #0, r0, c0, c6',
    'mrc p0, #0, r0, c0, c12', 'mrrc p0, #1, r0, r1, c4', 'mrrc p0, #0, r0, r1, c5',
]
# Operands the architecture makes UNPREDICTABLE: MCR from PC and SP, MCRR from
# SP, MRRC to one register twice.
REFUSED = ['.inst.w 0xee00f010', '.inst.w 0xee00d010', '.inst.w 0xec4d0000',
           '.inst.w 0xec500000']


def cases():
    """(instruction, Rt, Rt2, Non-secure?, expected r0, r1, OUT, OE)"""
    for ns in (False, True):
        visible = PINS & (NSMASK if ns else ALL)
        for text, rt, rt2, reg, op, data, bits in forms():
            state = {'out': OUT, 'oe': OE}
            bits &= visible
            state[reg] = state[reg] & ~bits | apply(state[reg], op, data) & bits
            yield text, rt, rt2, ns, rt, rt2, state['out'], state['oe']
        for value, c in ((OUT, 0), (OE, 4)):
            low, high = value & visible & 0xffffffff, (value & visible) >> 32
            yield f'mrc p0, #0, r0, c0, c{c}', A, B, ns, low, B, OUT, OE
            yield f'mrc p0, #0, r0, c0, c{c + 1}', A, B, ns, high, B, OUT, OE
            yield f'mrrc p0, #0, r0, r1, c{c}', A, B, ns, low, high, OUT, OE
    for text in RESERVED:
        yield text, A, B, False, NOCP, B, OUT, OE
    for text in REFUSED:
        yield text, A, B, False, UNDEFINSTR, B, OUT, OE
    # Last, so that the pad still shows it: the LED of a Pico 2 on.
    yield 'mcr p0, #6, r0, c0, c0', 25, B, False, 25, B, OUT | 1 << 25, OE


def source(table):
    """Two copies of each probe, and the table that gpioc-output.S runs."""
    probes = {text: n for n, text in enumerate(dict.fromkeys(row[0] for row in table))}
    lines = ['.syntax unified', '.cpu cortex-m33', '.thumb']
    for name, section in (('s', '.text'), ('ns', '.section .ns_text, "ax"')):
        lines.append(section)
        for text, n in probes.items():
            if name == 's' or text not in RESERVED + REFUSED:
                lines += ['.thumb_func', f'{name}{n}:', text, 'bx lr']
    lines += ['.section .table, "a"', '.global table', 'table:']
    for text, rt, rt2, ns, *_ in table:
        lines.append(f'.word {rt}, {rt2}, {"ns" if ns else "s"}{probes[text]}')
    return '\n'.join([*lines, '.word 0, 0, 0', ''])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--rom', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    table = list(cases())
    with tempfile.TemporaryDirectory(prefix='gpioc-output-') as temp:
        root = Path(temp)
        guest = root / 'guest.elf'
        (root / 'probes.S').write_text(source(table))
        subprocess.run([
            'arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse', '-nostdlib',
            *(f'-D{name}{half}={value >> 32 * half & 0xffffffff:#x}'
              for name, value in (('OUT', OUT), ('OE', OE), ('NSMASK', NSMASK))
              for half in (0, 1)),
            f'-Wl,-T,{HERE / "isolation.ld"}', '-Wl,--section-start=.table=0x20004000',
            str(HERE / 'gpioc-output.S'), str(root / 'probes.S'), '-o', str(guest)], check=True)
        with target(args.qemu, root, 'rp2350-pico2', [
                '-kernel', str(guest), '-bios', str(args.rom.resolve()),
                '-icount', 'shift=0,sleep=off']) as (command, qmp):
            def read(address):
                return int(command(f'readl {address:#x}').split()[1], 16)

            deadline = time.monotonic() + 20
            while read(0x20001000) != 0x434f4d50:
                require(time.monotonic() < deadline, 'guest completion')
                time.sleep(.01)
            for n, (text, rt, rt2, ns, *expected) in enumerate(table):
                words = [read(0x20010000 + 24 * n + 4 * i) for i in range(6)]
                observed = [*words[:2], words[2] | words[3] << 32, words[4] | words[5] << 32]
                require(observed == expected,
                        f'{"Non-secure" if ns else "Secure"} {text} with {rt:#x}, {rt2:#x}: '
                        f'{[hex(v) for v in observed]}, expected {[hex(v) for v in expected]}')
            pad = qmp_command(qmp, 'qom-get',
                              {'path': '/machine/pads0', 'property': 'pin-state25'})
            require(pad & 3 == 3, f'GPIO25 pad: {pad:#x}')
        args.output.write_text(json.dumps(dict(
            status='passed', cases=len(table), qemu_sha256=sha(args.qemu),
            rom_sha256=sha(args.rom), guest_sha256=sha(guest)), indent=2) + '\n')
        print(f'PASS {len(table)} GPIO coprocessor instructions')


if __name__ == '__main__':
    main()
