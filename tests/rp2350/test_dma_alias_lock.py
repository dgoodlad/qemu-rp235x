#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for finite channel alias/LOCK/reset contract."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-alias-lock.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Derived from the written reference contract, not from a guest dump.
    for mode, phase, stage, successes, errors, resets in (
            (1, 0, 1, 0, 1, 1), (2, 4, 2, 9, 5, 5),
            (3, 0, 3, 2, 1, 1), (4, 9, 2, 19, 10, 10)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=82", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-alias-lock.c"), "-o", str(path / "case82.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=82, manifest=manifest_path,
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
        runner.require(record["cores"][0] == [0, 0, 82, 0, phase, successes,
                       0, errors, stage, 0, 0, resets, 0, 0, 0, 0, 0, 0x2468ace0],
                       "independent phase/stage/transfer/reset counters")
        runner.require(record["cores"][1] == [0, 1, 82, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_phase": phase, "expected_stage": stage,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS failed-write LOCK / alias LOCK / manual unlock / AL2 map controls (host only)")


if __name__ == "__main__":
    main()
