#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for actual NSP CPU MPU address confidentiality."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-cpu-ns-hide.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    for mode, stage in ((1, 3), (2, 4), (3, 6), (4, 7)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DREFERENCE_MODE={mode}", f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "dma-cpu-ns.S"), str(runner.HERE / "dma-cpu-ns-hide.c"),
            "-o", str(path / "case94.elf")], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=94, manifest=manifest_path,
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
        runner.require(record["cores"][0] == [0, 0, 94, 0, stage - 1,
                       stage - 1, 0, (1 << (stage - 1)) - 1, stage,
                       *([0] * 8), 0x2468ace0],
                       "independent NS progress and no CPU faults")
        runner.require(record["cores"][1] == [0, 1, 94, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        history = []
        for index, value in enumerate([0x20006000, 0x200060a1, 0, 1, 0, 3,
                                       0x20006800, 0x200068a3], 1):
            history += [0, 0, 0x20070000, value, 0, 0] if index <= stage else [0] * 6
        runner.require(record["memory_observations"] == [history, [0] * 48],
                       "actual NS returned values, not wrong references")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS ignored-HIDE/overhidden-flags/stale-P/sticky-HIDE controls (host only)")


if __name__ == "__main__":
    main()
