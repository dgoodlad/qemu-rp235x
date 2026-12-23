#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only static MPU interpretation rejection controls; never target inputs."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-boundary.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Independent first disagreements: overlap at byte32; last allowed byte63;
    # first default-admitted byte128. Width1/source direction comes first.
    for mode, progress in ((1, [1, 0, 1]), (2, [2, 1, 1]), (3, [5, 2, 3])):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        elf = path / "case71.elf"
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=71", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-boundary.c"), "-o", str(elf)], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=71, manifest=manifest_path,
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
            runner.require(row[:7] == [0, core, 71, 0, *progress] and
                           row[12:] == [0, 0, 0, 0, 0, 0x2468ace0],
                           "classification rejection at derived phase, no CPU exception")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_progress": progress,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS three static MPU reference rejections at phases1/2/5 (host only)")


if __name__ == "__main__":
    main()
