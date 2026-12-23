# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only injected early faults: no silicon eligibility or containment claim."""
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


def observe(args, case, stage, temp):
    source = args.source.read_text()
    if stage == "shcsr":
        old = "SHCSR = (1 << 16) | (1 << 17) | (1 << 18) | (1 << 19);"
        new = old.replace("SHCSR", "REG(0x8000)")
    elif stage == "seccfg":
        old = "REG(0x500004d0) = 0x3eb;"
        new = "REG(0x8000) = 0x3eb;"
    elif stage == "store":
        old = ("REG(0x400e0000) = 0x4770205a;" if case == 14 else
               "REG(base) = 0x4770205a;")
        new = "REG(0x8000) = 0x4770205a;"
    else:
        old = ("r->value[0] = probe_load(0x400e0000);" if case == 14 else
               "r->value[0] = REG(base);\n        probe_fetch(base | 1);")
        new = "r->value[0] = probe_load(0x8000);" + (
            "" if case == 14 else "\n        probe_fetch(base | 1);")
    runner.require(source.count(old) == 1, "unique injection site")
    guest = temp / "guest.c"
    guest.write_text(source.replace(old, new))
    start = temp / "start.S"
    # An unsafe pre-push pop must not depend on a conveniently zero incoming R4.
    start.write_text((runner.HERE / "start.S").read_text().replace(
        "    b main", "    ldr r4, =0x8001\n    b main", 1))
    elf = temp / "fault.elf"
    subprocess.run(["arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
                    "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
                    f"-DCASE={case}", f"-Wl,-T,{runner.HERE / 'guest.ld'}",
                    str(start), str(guest), "-o", str(elf)], check=True)
    symbols = {p[2]: int(p[0], 16) for line in subprocess.check_output(
        ["arm-none-eabi-nm", str(elf)], text=True).splitlines()
        if len(p := line.split()) == 3}
    qmp = temp / "qmp"
    qtest = temp / "qtest"
    command = [str(args.qemu), "-M", "rp2350", "-accel",
               "tcg,thread=single", "-icount", "shift=0,sleep=off", "-display",
               "none", "-serial", "none", "-monitor", "none", "-kernel", str(elf),
               "-bios", str(args.rom), "-qmp", f"unix:{qmp},server=on,wait=off",
               "-qtest", f"unix:{qtest},server=on,wait=off", "-qtest-log", "/dev/null"]
    with (temp / "qemu.log").open("w+") as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 5
            while not qmp.exists():
                runner.require(process.poll() is None and time.monotonic() < deadline,
                               "QEMU startup")
                time.sleep(0.01)
            samples = []
            for _ in range(2):
                time.sleep(0.05)
                samples.append(runner.qmp_registers(qmp, process, deadline))
            with socket.socket(socket.AF_UNIX) as client:
                client.settimeout(2)
                client.connect(str(qtest))
                stream = client.makefile("rwb", buffering=0)
                cores = []
                for core in (0, 1):
                    stream.write(f"read {0x20001000 + core * 256:#x} 72\n".encode())
                    reply = stream.readline().decode().strip()
                    runner.require(reply.startswith("OK 0x"), "qtest mailbox")
                    cores.append(list(struct.unpack("<18I", bytes.fromhex(reply[5:]))))
            pcs = [[int(pc, 16) for pc in re.findall(r"R15=([0-9a-fA-F]+)", s)]
                   for s in samples]
            ipsrs = [[int(x, 16) & 0x1ff for x in re.findall(
                r"XPSR=([0-9a-fA-F]+)", s)] for s in samples]
            stop = symbols.get("unexpected_fault_stop")
            exception = 3 if stage == "shcsr" else 5
            active = (0,) if stage == "seccfg" else (0, 1)
            safe = (stop is not None and all(len(p) == 2 and all(
                p[c] in (stop, stop + 2) for c in active) for p in pcs) and
                all(len(p) == 2 and all(p[c] == exception for c in active)
                    for p in ipsrs) and
                all(cores[c][0] == 0 and cores[c][3] == 0 and cores[c][12:17] ==
                    [1, exception, 0x8200, 0, 0x8000] for c in active))
            if stage == "seccfg":
                # Core1 has not passed the shared setup publication barrier.
                safe = safe and cores[1][0] == 0 and cores[1][12] == 0 and all(
                    0x20000000 <= p[1] < 0x20002000 for p in pcs)
            record = {"case": case, "stage": stage, "contained": safe,
                      "stop": stop, "pcs": pcs, "ipsrs": ipsrs, "cores": cores,
                      "guest_sha256": runner.sha(elf)}
        finally:
            process.terminate()
            process.wait(timeout=5)
        log.seek(0)
        runner.require(process.returncode in (0, -15), "backend teardown")
        text = log.read()
        runner.require("ERROR: AddressSanitizer" not in text and
                       "runtime error:" not in text, "sanitizer")
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--source", type=Path, default=runner.HERE / "guest.c")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    records = []
    for case, stages in ((14, ("store", "load")), (27, ("store", "load")),
                         (41, ("shcsr", "seccfg")), (42, ("shcsr",))):
        for stage in stages:
            with tempfile.TemporaryDirectory(prefix="rp2350-fault-") as temp:
                records.append(observe(args, case, stage, Path(temp)))
    args.output.write_text(json.dumps(records, indent=2) + "\n")
    runner.require(all(r["contained"] for r in records),
                   "unexpected fault escaped fail-stop handler; inspect records")
    print("PASS seven early-fault injections, both cores sampled twice (emulator only)")


if __name__ == "__main__":
    main()
