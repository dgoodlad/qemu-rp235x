#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only discriminators for actual DMA MPU address confidentiality."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-mpu-hide.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    for mode, completed, successes, errors, stage in (
            (1, 3, 3, 0, 3), (2, 4, 4, 0, 4),
            (3, 5, 5, 0, 5), (4, 11, 9, 2, 11)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=85", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-mpu-hide.c"), "-o", str(path / "case85.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=85, manifest=manifest_path,
                                     guests=path, qemu=args.qemu.resolve(),
                                     rom=args.rom.resolve(), output=output)
        try:
            runner.run_case(invocation, manifest)
        except ValueError as error:
            runner.require(str(error) == "blocked/failed/incomplete execution",
                           f"unexpected rejection: {error}")
        else:
            raise ValueError("wrong reference accepted")
        record = json.loads(output.read_text())
        runner.require(record["status"] == "timeout" and
                       record["qemu_exitcode"] in (0, -15) and
                       "error" not in record, "clean fail-stop observation")
        runner.require(record["cores"][0] == [0, 0, 85, 0, completed,
                       successes, errors, 0, stage, *([0] * 8), 0x2468ace0],
                       "independent completed/read/error/CPU fault rejection point")
        runner.require(record["cores"][1] == [0, 1, 85, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS ignored-HIDE/flag-masking/Secure-hiding/sticky-HIDE controls (host only)")


if __name__ == "__main__":
    main()
