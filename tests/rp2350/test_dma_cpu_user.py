#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only discriminators for actual Secure-unprivileged CPU access."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-cpu-user.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # stage/completed/admitted/recovered/user-mask/actualfaults/validBFAR
    for mode, stage, completed, admitted, recovered, mask, faults, bfar in (
            (1, 2, 1, 1, 0, 3, 0, 0), (2, 1, 0, 0, 0, 1, 0, 0),
            (3, 6, 5, 3, 2, 63, 3, 0x50000498),
            (4, 4, 3, 3, 0, 15, 1, 0x50000140)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=83", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-cpu-user.c"), "-o", str(path / "case83.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=83, manifest=manifest_path,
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
        # Missing expected faults stop in Thread; unexpected faults retain status.
        expected = [0, 0, 83, 0, completed, admitted, recovered, mask, stage,
                    0, 0, 0, faults, 5 if faults else 0,
                    0x8200 if faults else 0, 0, bfar, 0x2468ace0]
        runner.require(record["cores"][0] == expected,
                       "independent stage/context/fault counters and syndrome")
        runner.require(record["cores"][1] == [0, 1, 83, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS SU-NSP/public-SECCFG/unprivileged-write/SP-private controls (host only)")


if __name__ == "__main__":
    main()
