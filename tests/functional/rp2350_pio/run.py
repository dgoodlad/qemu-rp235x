# SPDX-License-Identifier: GPL-2.0-or-later
"""A small qtest protocol client for the RP2350 PIO tests."""


class InvalidFixture(Exception):
    """QEMU or the qtest connection did not answer as expected."""


def uint(value, bits):
    return type(value) is int and 0 <= value < (1 << bits)


class QTest:
    def __init__(self, connection):
        self.connection = connection
        self.stream = connection.makefile("rwb", buffering=0)
        self.now = 0

    def command(self, command):
        self.stream.write((command + "\n").encode("ascii"))
        while True:
            line = self.stream.readline(4096)
            if not line:
                raise InvalidFixture(f"qtest EOF after {command}")
            answer = line.decode("ascii").strip().split()
            if answer[:1] == ["IRQ"]:
                continue
            if not answer or answer[0] != "OK":
                raise InvalidFixture(f"qtest {command}: {' '.join(answer)}")
            return answer[1:]

    def read(self, address):
        answer = self.command(f"readl {address:#x}")
        if len(answer) != 1:
            raise InvalidFixture("malformed readl response")
        value = int(answer[0], 0)
        if not uint(value, 32):
            raise InvalidFixture("readl response exceeds 32 bits")
        return value

    def write(self, address, value):
        self.command(f"writel {address:#x} {value:#x}")

    def advance(self, target, quantum):
        while self.now < target:
            step = min(target - self.now, quantum) if quantum else target - self.now
            answer = self.command(f"clock_step {step}")
            if len(answer) != 1 or int(answer[0], 0) != self.now + step:
                raise InvalidFixture(f"clock_step returned {answer}, expected {self.now + step}")
            self.now += step
