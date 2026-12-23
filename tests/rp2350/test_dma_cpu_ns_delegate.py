#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for actual NS CPU MPU P delegation."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-cpu-ns-delegate.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # First failed assertion: NS progress, DMA successes/errors, attempted stage.
    for mode, complete, success, errors, stage, faults, transfers in (
            (1, 0, 1, 0, 1, 0, 1), (2, 2, 2, 0, 3, 1, 2),
            (3, 4, 2, 1, 5, 2, 3), (4, 4, 2, 0, 12, 2, 2)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DREFERENCE_MODE={mode}", f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "dma-cpu-ns.S"), str(runner.HERE / "dma-cpu-ns-delegate.c"),
            "-o", str(path / "case93.elf")], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=93, manifest=manifest_path,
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
        runner.require(record["cores"][0] == [0, 0, 93, 0, complete,
                       success, errors, (1 << complete) - 1, stage, 0, 0, transfers,
                       faults, 5 if faults else 0, 0x8200 if faults else 0, 0,
                       0x50000508 if faults else 0, 0x2468ace0],
                       "independent NS/DMA progress and validity-qualified fault syndrome")
        runner.require(record["cores"][1] == [0, 1, 93, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        history = []
        for index, (user, value, address) in enumerate([
                (0, 0, 0), (0, 0x20006003, 0), (1, 0, 0x50000508),
                (1, 0x6d10e953, 0x50000508), (0, 0, 0), (0, 0x20006001, 0)], 1):
            reached = index <= (1 if mode == 1 else 3 if mode == 2 else 5 if mode == 3 else 4)
            if not reached:
                history += [0] * 6
            elif mode == 2 and index == 3:
                history += [user, 0, 0x20070000, 0, 0, 0]
            else:
                history += [user, 0, 0x20070000, value, 0x8200 if address else 0, address]
        runner.require(record["memory_observations"] == [history, [0] * 36],
                       "actual NS history and no unexpected-fault snapshot commit")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS NSP-set/NSU-denial/NSP-clear/DMA-enforcement controls (host only)")


if __name__ == "__main__":
    main()
