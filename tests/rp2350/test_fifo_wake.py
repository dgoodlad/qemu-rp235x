#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only semantic controls; altered guests never qualify physical execution."""
import argparse
import json
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time

import run as runner


def observe(args, name, defines, failed, status, pending):
    elf = args.output / f"{name}.elf"
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib", "-DCASE=69",
        *[f"-D{v}" for v in defines],
        f"-Wl,-T,{runner.HERE / 'fifo-wake.ld'}",
        str(runner.HERE / "start.S"), str(runner.HERE / "fifo-wake.c"),
        "-o", str(elf)], check=True)
    symbols = {p[2]: int(p[0], 16) for line in subprocess.check_output(
        ["arm-none-eabi-nm", str(elf)], text=True).splitlines()
        if len(p := line.split()) == 3}
    stop = symbols["unexpected_fault_stop" if failed else "fifo_wait"]
    with tempfile.TemporaryDirectory(prefix="rp2350-wake-") as temp:
        path = Path(temp)
        qmp, qtest = path / "qmp", path / "qtest"
        command = [str(args.qemu), "-M", "rp2350,silicon-profile=a2", "-S",
                   "-accel", "tcg,thread=single", "-icount", "shift=0,sleep=off",
                   "-display", "none", "-serial", "none", "-monitor", "none",
                   "-kernel", str(elf), "-bios", str(args.rom),
                   "-qmp", f"unix:{qmp},server=on,wait=off",
                   "-qtest", f"unix:{qtest},server=on,wait=off", "-qtest-log", "/dev/null"]
        with (args.output / f"{name}.log").open("w+") as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            monitor = socket.socket(socket.AF_UNIX)
            try:
                deadline = time.monotonic() + 5
                while not qmp.exists() or not qtest.exists():
                    runner.require(process.poll() is None and time.monotonic() < deadline,
                                   "control startup")
                    time.sleep(0.01)
                # Connect while paused: accepting a new monitor connection can
                # otherwise starve behind a runnable single-TCG polling peer.
                monitor.settimeout(3)
                monitor.connect(str(qmp))
                monitor_stream = monitor.makefile("rwb", buffering=0)
                json.loads(monitor_stream.readline())
                runner.qmp_command(monitor_stream, "qmp_capabilities")

                def hmp(command):
                    return runner.qmp_command(monitor_stream, "human-monitor-command",
                                              {"command-line": command})

                runner.qmp_command(monitor_stream, "cont")
                samples = []
                for _ in range(2):
                    time.sleep(0.1)
                    runner.qmp_command(monitor_stream, "stop")
                    registers = hmp("info registers -a")
                    with socket.socket(socket.AF_UNIX) as client:
                        client.settimeout(2)
                        client.connect(str(qtest))
                        stream = client.makefile("rwb", buffering=0)

                        def words(address, count):
                            stream.write(f"read {address:#x} {count * 4}\n".encode())
                            reply = stream.readline().decode().strip()
                            runner.require(reply.startswith("OK 0x"), "control read")
                            return list(struct.unpack(f"<{count}I", bytes.fromhex(reply[5:])))

                        cores = [words(0x20001000 + c * 256, 18) for c in (0, 1)]
                        phase = words(0x20001200, 1)[0]
                    hmp("cpu 0")

                    def register(address):
                        text = hmp(f"x /1wx {address:#x}")
                        values = re.findall(r":\s+0x([0-9a-fA-F]+)", text)
                        runner.require(len(values) == 1, f"CPU0 register read: {text}")
                        return int(values[0], 16)

                    actual_status = register(0xd0000050)
                    actual_pending = register(0xe000e200) & ((1 << 25) | (1 << 27))
                    pcs = [int(pc, 16) for pc in re.findall(r"R15=([0-9a-fA-F]+)", registers)]
                    ipsrs = [int(x, 16) & 0x1ff for x in re.findall(r"XPSR=([0-9a-fA-F]+)", registers)]
                    runner.require(len(pcs) == 2 and pcs[0] in (stop, stop + 2) and
                                   ipsrs == [0, 0] and phase == 1,
                                   "control did not remain at expected first-phase stop")
                    runner.require(actual_status == status and actual_pending == pending,
                                   "control FIFO/pending discrimination")
                    runner.require(cores[0][0] == cores[1][0] == 0 and
                                   cores[0][3] == (0 if failed else 0x13579bdf) and
                                   cores[1][3] == 0x13579bdf and
                                   cores[0][12:17] == cores[1][12:17] == [0] * 5,
                                   "control passed or unexpected exception")
                    if failed:
                        runner.require(cores[0][6:8] == [status, pending] and
                                       cores[0][11] == 1, "failed-wake evidence")
                    else:
                        runner.require(cores[0][6:12] == [0] * 6,
                                       "stalled control advanced past WFE")
                    samples.append({"pcs": pcs, "ipsrs": ipsrs, "phase": phase,
                                    "fifo_st": actual_status, "pending": actual_pending,
                                    "cores": cores})
                    runner.qmp_command(monitor_stream, "cont")
            finally:
                monitor.close()
                process.terminate()
                process.wait(timeout=5)
            runner.require(process.returncode in (0, -15), "control backend teardown")
            log.seek(0)
            text = log.read()
            runner.require("ERROR: AddressSanitizer" not in text and
                           "runtime error:" not in text, "control sanitizer")
    return {"name": name, "host_only_altered_guest": True,
            "qmp_paused_for_observation": True, "defines": defines,
            "guest_sha256": runner.sha(elf), "stop": stop, "samples": samples,
            "qemu_sha256": runner.sha(args.qemu), "qemu_exitcode": process.returncode}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    records = []
    for name, defines, failed, status, pending in (
            ("sevonpend-off", ["WAKE_SCR=0"], False, 3, 1 << 25),
            ("wrong-bank", ["SEND_MODE=1"], True, 2, 1 << 27),
            ("event-only", ["SEND_MODE=2"], True, 2, 0),
            ("no-send", ["SEND_MODE=3"], False, 2, 0)):
        records.append(observe(args, name, defines, failed, status, pending))
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS four FIFO wake semantic controls, sampled twice (host only)")


if __name__ == "__main__":
    main()
