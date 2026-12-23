#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Real qtest regressions: idle clocks cost no callbacks; wakeups retain phase."""
import importlib.util
import os
from pathlib import Path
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
PIO = 0x50200000
FIXTURE = 0x10000000


class IdleScheduling(unittest.TestCase):
    def run_device(self, action, blocks, expected_edges):
        with tempfile.TemporaryDirectory(prefix='pio-idle-') as directory:
            directory = Path(directory)
            endpoint = directory / 'qtest'
            trace = directory / 'trace'
            with (directory / 'log').open('w+') as log:
                process = subprocess.Popen([str(QEMU), '-machine',
                    f'rp2350-pio-fixture,pio-count={blocks}', '-accel', 'qtest',
                    '-display', 'none', '-qtest-log', '/dev/null', '-qtest',
                    f'unix:{endpoint},server=on,wait=off', '-trace',
                    f'enable=rp2350_pio_edge,file={trace}'], stdout=log, stderr=log)
                connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                connection.settimeout(5)
                try:
                    deadline = time.monotonic() + 5
                    while True:
                        try:
                            connection.connect(str(endpoint))
                            break
                        except (FileNotFoundError, ConnectionRefusedError):
                            if process.poll() is not None or time.monotonic() >= deadline:
                                self.fail('qtest startup failed')
                            time.sleep(.01)
                    client = transport.QTest(connection)
                    action(client)
                    client.stream.close()
                finally:
                    connection.close()
                    receipt = host.finish(process, log)
                self.assertEqual(receipt['host_status'], 'PASS', receipt)
            edges = trace.read_text().count('rp2350_pio_edge')
            print(f'{self.id()} blocks={blocks} source_edges={edges}', flush=True)
            self.assertEqual(edges, expected_edges, f'source callbacks: {edges}')

    def test_disabled_divider_keeps_fractional_phase_without_callbacks(self):
        def action(q):
            # Divider 2.5 pulses at source edges 1,3,6,8,... even disabled.
            q.write(PIO + 0xc8, 0x28000)
            q.write(PIO + 0x48, 0xe021)  # SET X,1
            q.advance(1000035, 0)  # Last elapsed edge100003; next pulse100006.
            q.write(PIO, 1)
            q.advance(1000059, 0)
            self.assertEqual(q.read(PIO + 0xd4), 0)
            q.advance(1000060, 0)
            self.assertEqual(q.read(PIO + 0xd4), 1)
            q.write(PIO, 0)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 3)

    def test_running_divider_gap_retains_next_instruction_deadline(self):
        def action(q):
            q.write(PIO + 0xc8, 0x28000)  # divider2.5: pulses1,3,6
            for i in range(3):
                q.write(PIO + 0x48 + 4 * i, 0xe021 + i)
            q.write(PIO, 1)
            q.advance(10, 0)
            self.assertEqual(q.read(PIO + 0xd4), 1)
            q.advance(29, 0)
            self.assertEqual(q.read(PIO + 0xd4), 1)
            q.advance(30, 0)
            self.assertEqual(q.read(PIO + 0xd4), 2)
            q.advance(59, 0)
            self.assertEqual(q.read(PIO + 0xd4), 2)
            q.advance(60, 0)
            self.assertEqual(q.read(PIO + 0xd4), 3)
            q.write(PIO, 0)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 6)

    def test_wait_wakes_on_pin_and_preserves_synchronizer_latency(self):
        def action(q):
            q.write(PIO + 0x48, 0x2083)  # WAIT 1 GPIO3
            q.write(PIO + 0x4c, 0x80a0)  # blocking PULL
            q.write(PIO, 1)
            q.advance(1000005, 0)
            self.assertEqual(q.read(PIO + 0xd4), 0)
            q.write(FIXTURE, 8)
            q.advance(1000029, 0)
            self.assertEqual(q.read(PIO + 0xd4), 0)
            q.advance(1000030, 0)
            self.assertEqual(q.read(PIO + 0xd4), 1)
            q.advance(2000005, 0)
            q.write(PIO + 0x10, 0x963ca571)
            q.advance(2000010, 0)
            self.assertEqual(q.read(PIO + 0xd4), 2)
            q.write(PIO, 0)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 6)

    def test_disabled_forced_wait_retries_on_source_edge_not_divider(self):
        def action(q):
            q.write(PIO + 0x38, 4)  # bypass GPIO2
            q.write(PIO + 0xe0, 0x80000)  # disabled SM1 divider8
            q.advance(1000065, 0)
            q.write(PIO + 0xf0, 0x2082)  # forced WAIT 1 GPIO2
            self.assertEqual(q.read(PIO + 0xe4) >> 31, 1)
            q.advance(1000095, 0)
            q.write(FIXTURE, 4)
            q.advance(1000099, 0)
            self.assertEqual(q.read(PIO + 0xe4) >> 31, 1)
            q.advance(1000100, 0)
            self.assertEqual(q.read(PIO + 0xe4) >> 31, 0)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 2)

    def test_remote_irq_wakeup_preserves_same_edge_commit_fence(self):
        for forced, complete in ((True, 1000070), (False, 1000080)):
            def action(q):
                peer = 0x50300000
                q.write(peer + 0x48, 0x20c0)  # WAIT 1 IRQ0
                q.write(peer + 0x4c, 0x2084)  # terminal WAIT GPIO4
                q.write(PIO + 0x48, 0xc018)  # IRQ SET NEXT,0
                q.write(PIO + 0x4c, 0x2084)
                q.write(peer, 1)
                q.advance(1000065, 0)
                q.write(PIO + 0xd8 if forced else PIO, 0xc018 if forced else 1)
                q.advance(complete - 1, 0)
                self.assertEqual(q.read(peer + 0xd4), 0)
                q.advance(complete, 0)
                self.assertEqual(q.read(peer + 0xd4), 1)
                q.advance(2000000, 0)
            with self.subTest(forced=forced):
                self.run_device(action, 3, 3 if forced else 4)

    def test_disabled_dreq_binding_and_reconcile_wake_without_synchronous_offer(self):
        def action(q):
            peer = 0x11000000
            q.advance(1000065, 0)
            q.write(peer, 1)
            q.write(peer + 4, 0)
            q.write(peer + 0x1c, 1)
            q.write(peer + 0x10, 1)  # bind, not a synchronous offer
            self.assertEqual(q.read(peer + 0x24), 0)
            q.advance(1000069, 0)
            self.assertEqual(q.read(peer + 0x24), 0)
            q.advance(1000070, 0)
            self.assertEqual(q.read(peer + 0x24), 1)
            q.advance(2000065, 0)
            self.assertEqual(q.read(peer + 0x24), 4)
            q.write(peer + 0x10, 7)  # peer discards its credits, then reconciles
            q.write(peer + 0x10, 5)
            self.assertEqual(q.read(peer + 0x24), 4)
            q.advance(3000065, 0)
            self.assertEqual(q.read(peer + 0x24), 8)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 8)

    def test_disabled_output_remaps_both_pins_and_oe_at_next_edge(self):
        def action(q):
            q.write(PIO + 0xdc, 1 << 26)
            q.write(PIO + 0xd8, 0xe001)
            q.write(PIO + 0xd8, 0xe081)
            self.assertEqual([q.read(FIXTURE + o) for o in (4, 8)], [1, 1])
            q.advance(1000065, 0)
            q.write(PIO + 0x168, 16)
            q.advance(1000069, 0)
            self.assertEqual([q.read(FIXTURE + o) for o in (4, 8)], [1, 1])
            q.advance(1000070, 0)
            self.assertEqual([q.read(FIXTURE + o) for o in (4, 8)], [65536, 65536])
            q.advance(2000000, 0)
        for blocks in (1, 3):
            with self.subTest(blocks=blocks):
                self.run_device(action, blocks, 1)

    def test_standalone_reset_release_wakes_bound_dreq(self):
        def action(q):
            q.command('set_irq_in /machine/pio reset 0 1')
            q.write(0x1100001c, 1)
            q.write(0x11000010, 1)
            q.advance(1000065, 0)
            self.assertEqual(q.read(0x11000024), 0)
            q.command('set_irq_in /machine/pio reset 0 0')
            q.advance(1000069, 0)
            self.assertEqual(q.read(0x11000024), 0)
            q.advance(1000070, 0)
            self.assertEqual(q.read(0x11000024), 1)
            q.advance(2000000, 0)
            self.assertEqual(q.read(0x11000024), 4)
        self.run_device(action, 1, 4)

    def test_request_reentry_does_not_skip_quantized_source_edges(self):
        # Two due source edges share each integer-nanosecond timestamp.
        # This tests quantization, not a supported silicon clock frequency.
        for blocks in (1, 3):
            for reentry in (0, 1):
                def action(q):
                    q.write(FIXTURE + 0xc, 2000000000)
                    for i in range(32):
                        q.write(PIO + 0x48 + 4 * i, 0xe020 | i)
                    q.write(0x1100001c, 1)
                    q.write(0x11000088, reentry)  # offer -> rejected reconcile
                    q.write(0x11000010, 1)
                    q.write(PIO, 1)
                    q.advance(10, 0)
                    self.assertEqual(q.read(PIO + 0xd4), 20)
                    self.assertEqual(q.read(0x11000024), 4)
                with self.subTest(blocks=blocks, reentry=reentry):
                    self.run_device(action, blocks, 20)


if __name__ == '__main__':
    unittest.main()
