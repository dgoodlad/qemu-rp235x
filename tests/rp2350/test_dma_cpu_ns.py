#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only discriminators for actual Non-secure CPU channel access."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-cpu-ns.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Failure stage, completed/admitted/recovered probes, actual faults, valid BFAR.
    for mode, stage, completed, admitted, recovered, faults, bfar in (
            (1, 2, 1, 1, 0, 0, 0), (2, 1, 0, 0, 0, 0, 0),
            (3, 10, 9, 6, 3, 4, 0x5000048c),
            (4, 8, 7, 6, 1, 2, 0x50000140)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "dma-cpu-ns.S"),
            str(runner.HERE / "dma-cpu-ns.c"), "-o", str(path / "case86.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=86, manifest=manifest_path,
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
        expected = [0, 0, 86, 0, completed, admitted, recovered,
                    (1 << completed) - 1, stage, 0, 0, 0, faults,
                    5 if faults else 0, 0x8200 if mode in (3, 4) else 0,
                    0, bfar, 0x2468ace0]
        runner.require(record["cores"][0] == expected,
                       "independent progress, fault counters and valid syndrome")
        runner.require(record["cores"][1] == [0, 1, 86, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        # Independent per-stage values; never derive a negative expectation
        # from the production manifest or the result under test.
        history = []
        probes = [(7, 0), (0x20004100, 0), (0, 0),
                  (0x6d10e953, 0x50000180), (7, 0), (0x20004000, 0),
                  (0, 0), (0x6d10e953, 0x50000140),
                  (0, 0x50000140), (0, 0x5000048c)]
        for index, (value, address) in enumerate(probes, 1):
            if index > stage:
                history += [0] * 6
            elif index == stage and mode in (3, 4):
                # Unexpected fault has not returned or committed its snapshot.
                history += [1, 0, 0x20070000, 0, 0, 0]
            else:
                history += [int(index >= 5), 0, 0x20070000, value,
                            0x8200 if address else 0, address]
        runner.require(record["memory_observations"] == [history, [0] * 60],
                       "actual NS context/history and no unexpected-fault repair")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS NSP-private/public-SECCFG/NSU-write/NSU-private controls (host only)")


if __name__ == "__main__":
    main()
