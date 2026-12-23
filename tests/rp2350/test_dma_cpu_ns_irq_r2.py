#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for revised90 INTS visibility and CPU bank access."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-cpu-ns-irq-r2.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Failure stage, completed/admitted/recovered probes, actual faults, valid BFAR.
    for mode, stage, completed, admitted, recovered, faults, bfar in (
            (1, 3, 2, 2, 0, 0, 0),
            (2, 7, 6, 6, 0, 0, 0),
            (3, 9, 8, 8, 0, 1, 0x50000418),
            (4, 12, 11, 8, 3, 4, 0x50000428),
            (5, 3, 2, 2, 0, 0, 0),
            (6, 7, 6, 6, 0, 0, 0)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "dma-cpu-ns.S"),
            str(runner.HERE / "dma-cpu-ns-irq-r2.c"), "-o", str(path / "case90.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=90, manifest=manifest_path,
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
        expected = [0, 0, 90, 0, completed, admitted, recovered,
                    (1 << completed) - 1, stage, 0, 0, 0, faults,
                    5 if faults else 0, 0x8200 if faults else 0,
                    0, bfar, 0x2468ace0]
        runner.require(record["cores"][0] == expected,
                       "independent progress/fault counters and valid syndrome")
        runner.require(record["cores"][1] == [0, 1, 90, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        history = []
        probes = [(0, 0), (0, 0), (3, 0), (3, 0),
                  (0, 0), (0, 0), (1, 0), (1, 0),
                  (0x6d10e953, 0x50000418), (0, 0x50000418),
                  (0x6d10e953, 0x50000428), (0, 0x50000428)]
        for index, (value, address) in enumerate(probes, 1):
            user = int(5 <= index <= 10)
            if index > stage:
                history += [0] * 6
            elif index == stage and mode in (3, 4):
                # An unexpected fault must not return or commit its snapshot.
                history += [user, 0, 0x20070000, 0, 0, 0]
            else:
                history += [user, 0, 0x20070000, value,
                            0x8200 if address else 0, address]
        runner.require(record["memory_observations"] == [history, [0] * 72],
                       "actual NS context/history; unexpected fault unrepaired")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS six revised90 admission/denial/INTS-visibility controls (host only)")


if __name__ == "__main__":
    main()
