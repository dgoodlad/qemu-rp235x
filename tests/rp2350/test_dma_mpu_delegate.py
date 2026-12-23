#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for actual DMA-origin MPU privilege delegation."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-mpu-delegate.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Last completed operation, success/read-error/write-error, attempted stage.
    for mode, completed, success, reads, writes, stage in (
            (1, 3, 3, 0, 0, 3), (2, 3, 3, 0, 0, 4),
            (3, 6, 5, 1, 0, 7), (4, 8, 5, 1, 2, 9)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=84", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-mpu-delegate.c"), "-o", str(path / "case84.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=84, manifest=manifest_path,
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
        runner.require(record["cores"][0] == [0, 0, 84, 0, completed,
                       success, reads, writes, stage, *([0] * 8), 0x2468ace0],
                       "independent operation/counter/fault rejection point")
        runner.require(record["cores"][1] == [0, 1, 84, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS NSP-P/read-enforcement/SU-write/SU-read controls (host only)")


if __name__ == "__main__":
    main()
