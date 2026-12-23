#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Actual CPU/DMA/debugger code-write and chained-fetch policy discriminators."""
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    records = []
    for mode in range(10):
        elf = args.output.resolve() / f"cache-{mode}.elf"
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=0", f"-DMODE={mode}",
            f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "memory-cache.S"), str(runner.HERE / "memory-cache.c"),
            "-o", str(elf)], check=True)
        record = {"mode": mode, "guest_sha256": runner.sha(elf),
                  "qemu_sha256": runner.sha(args.qemu), "tree_sha256": runner.tree_id()}
        records.append(record)
        with tempfile.TemporaryDirectory(prefix="rp2350-cache-") as temp:
            path = Path(temp)
            command = [str(args.qemu.resolve()), "-M", "rp2350",
                       "-accel", "tcg,thread=single", "-icount", "shift=0,sleep=off",
                       "-display", "none", "-serial", "none", "-monitor", "none",
                       "-kernel", str(elf), "-qmp", f"unix:{path / 'qmp'},server=on,wait=off",
                       "-qtest", f"unix:{path / 'qtest'},server=on,wait=off",
                       "-qtest-log", "/dev/null", "-d", "in_asm",
                       "-D", str(args.output.resolve() / f"cache-{mode}.asm.log")]
            if mode >= 7:
                # Synthetic ROM at 0x42fa: STR r0,[r1]; ADDS r2,#1; B 0x4300;
                # then ADDS r2,#16; MOV r0,r2; BX lr. The store writes an
                # SAU register. While the SAU leaves the page Secure, both
                # sides of the IDAU fetch boundary are; once it makes the
                # page Non-secure, only fetches below 0x4300 stay exempt.
                rom = bytearray(32768)
                struct.pack_into("<6H", rom, 0x42fa, 0x6008, 0x3201, 0xe7ff,
                                 0x3210, 0x4610, 0x4770)
                bios = args.output.resolve() / f"cache-{mode}.bin"
                bios.write_bytes(rom)
                record["rom_sha256"] = runner.sha(bios)
                command += ["-bios", str(bios)]
            logpath = args.output / f"cache-{mode}.log"
            with logpath.open("w+") as log:
                process = subprocess.Popen(command, stdout=log, stderr=log)
                try:
                    deadline = time.monotonic() + 10
                    while not (path / "qtest").exists():
                        runner.require(process.poll() is None and time.monotonic() < deadline,
                                       "cache guest startup")
                        time.sleep(0.01)
                    with socket.socket(socket.AF_UNIX) as client, \
                            socket.socket(socket.AF_UNIX) as qmp:
                        client.settimeout(1)
                        qmp.settimeout(1)
                        client.connect(str(path / "qtest"))
                        qmp.connect(str(path / "qmp"))
                        stream = client.makefile("rwb", buffering=0)
                        control = qmp.makefile("rwb", buffering=0)
                        json.loads(control.readline())
                        runner.qmp_command(control, "qmp_capabilities")
                        patched = False
                        while time.monotonic() < deadline:
                            stream.write(b"read 0x20002000 72\n")
                            reply = stream.readline().decode().strip()
                            runner.require(reply.startswith("OK 0x"), reply)
                            words = list(struct.unpack("<18I", bytes.fromhex(reply[5:])))
                            record["words"] = words
                            if words[0] == 0x57414954 and not patched:
                                runner.require(words[1:7] == [17, 17, 34, 51, 0, 0x007e0059],
                                               "CPU and DMA code-write invalidation")
                                runner.qmp_command(control, "stop")
                                entry = 0x20040000 if mode == 6 else 0x20080ff0
                                code = 0xe7ff2044 if mode == 6 else 0xe0052044
                                stream.write(f"writel {entry:#x} {code:#x}\n".encode())
                                runner.require(stream.readline().strip() == b"OK", "debug code write")
                                stream.write(b"writel 0x2000203c 1\n")
                                runner.require(stream.readline().strip() == b"OK", "debug publication")
                                runner.qmp_command(control, "cont")
                                patched = True
                            if words[0] in (0x4641554c, 0x444f4e45, 0x42414421):
                                runner.qmp_command(control, "stop")
                                record["registers"] = runner.qmp_command(
                                    control, "human-monitor-command", {"command-line": "info registers -a"})
                                break
                            runner.require(process.poll() is None, "cache guest premature exit")
                            time.sleep(0.01)
                        else:
                            raise ValueError("cache guest ten-second deadline")
                        runner.require(patched and words[7] == 68, "debugger code-write invalidation")
                        if mode == 1:
                            runner.require(words[0] == 0x444f4e45 and words[8] == 68 and words[14] == 255,
                                           "CFGRESET restores canonical code access")
                        elif mode >= 7:
                            runner.require(words[0] == 0x4641554c and words[8:14] ==
                                           [7, 0, 0, 0x10, 0x4300, 17] and
                                           words[15:18] == [3, 17, 0xfffffff9],
                                           f"SAU change faults the next fetch at 0x4300: {words}")
                        else:
                            fault_pc = (0x20080042 if mode == 2 else
                                        0x20040004 if mode == 6 else 0x20081000)
                            policy = {3: 0xfb, 4: 0xfd, 5: 0xfe}.get(mode, 0xef)
                            code = 0xe7ff2044 if mode == 6 else 0xe0052044
                            runner.require(words[0] == 0x4641554c and words[8:15] ==
                                           [5, 0x100, 0, 0, fault_pc, code, policy],
                                           "actual instruction-fetch revocation at exact boundary")
                            runner.require(words[16] == (68 if mode in (4, 5) else 0) and
                                           bool(words[17] & 64) == (mode not in (4, 5)),
                                           "actual warm NSP call and correct exception stack security")
                            ipsrs = [int(v, 16) & 0x1ff for v in re.findall(
                                r"XPSR=([0-9a-fA-F]+)", record["registers"])]
                            runner.require(ipsrs == [5, 0], "actual core0 BusFault/core1 Thread")
                        runner.qmp_command(control, "quit")
                    process.wait(timeout=5)
                    runner.require(process.returncode == 0, "cache backend clean teardown")
                    if mode >= 7:
                        asm = (args.output / f"cache-{mode}.asm.log").read_text()
                        record["translations_at_4300"] = len(re.findall(r"^0x00004300:", asm, re.M))
                        runner.require(record["translations_at_4300"] == 1,
                                       "both warm crossings share one translation at 0x4300, "
                                       f"not {record['translations_at_4300']}")
                finally:
                    if process.poll() is None:
                        process.terminate()
                        process.wait(timeout=5)
                    record["exitcode"] = process.returncode
                    record["log"] = logpath.read_text()
                    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
                runner.require("Sanitizer" not in record["log"] and "runtime error:" not in record["log"],
                               "cache sanitizer diagnostics")
    print("PASS CPU/DMA/debugger code writes, cross-bank/same-page chained-fetch revocation, "
          "CFGRESET and SAU revocation across the ROM fetch boundary")


if __name__ == "__main__":
    main()
