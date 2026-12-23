#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Reject three wrong D01 byte/address interpretations, on the real host stack.

Altered reference guests are host-only and never physical execution candidates.
The unchanged production deadline is intentionally allowed to expire at fail-stop.
"""
import argparse
import json
from pathlib import Path
import subprocess
from types import SimpleNamespace

import run as runner


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    manifest_path = runner.HERE / "manifest-a2-dma-address.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Order: width, swap, read mode, write mode. First different byte is at
    # read-decrement phase12, write-decrement phase3, halfword BSWAP phase48.
    for mode, phase in ((1, 12), (2, 3), (3, 48)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        elf = path / "case70.elf"
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=70", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-address.c"), "-o", str(elf)], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=70, manifest=manifest_path,
                                     guests=path, qemu=args.qemu.resolve(),
                                     rom=args.rom.resolve(), output=output)
        try:
            runner.run_case(invocation, manifest)
        except ValueError as error:
            runner.require(str(error) == "blocked/failed/incomplete execution",
                           f"unexpected rejection: {error}")
        else:
            raise ValueError("wrong reference was accepted")
        record = json.loads(output.read_text())
        runner.require(record["status"] == "timeout" and
                       record["qemu_exitcode"] in (0, -15) and
                       "error" not in record, "clean fail-stop observation")
        for core, row in enumerate(record["cores"]):
            runner.require(row[:7] == [0, core, 70, 0, phase, phase * 128, phase * 128]
                           and row[12:] == [0, 0, 0, 0, 0, 0x2468ace0],
                           "data rejection at independently derived phase, no exception")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_first_rejected_phase": phase,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS three wrong-reference data rejections at phases12/3/48 (host only)")


if __name__ == "__main__":
    main()
