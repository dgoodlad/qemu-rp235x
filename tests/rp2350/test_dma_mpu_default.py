#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for actual DMA MPU unmatched global policy."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-mpu-default.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    for mode, stage, complete, admitted, read_errors, write_errors, minimum, level, write in (
            (1, 3, 2, 2, 0, 0, 1, 2, 0),
            (2, 7, 6, 6, 0, 0, 2, 1, 0),
            (3, 8, 7, 6, 1, 0, 2, 1, 1),
            (4, 11, 10, 8, 1, 1, 2, 3, 0)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=89", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-mpu-default.c"), "-o", str(path / "case89.elf")],
            check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=89, manifest=manifest_path,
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
                       "error" not in record,
                       f"expected clean fail-stop observation in {output}: "
                       f"status={record['status']} exit={record['qemu_exitcode']} "
                       f"error={record.get('error')}")
        expected = [0, 0, 89, 0, complete, admitted, read_errors, write_errors,
                    stage, minimum, level, write, *([0] * 5), 0x2468ace0]
        runner.require(record["cores"][0] == expected,
                       "independent progress/globalminimum/channel/direction/error counters")
        runner.require(record["cores"][1] == [0, 1, 89, 0x13579bdf,
                       *([0] * 13), 0x2468ace0], "peer waits READY0")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS SU-default/NSP-read/NSP-write/SP-default controls (host only)")


if __name__ == "__main__":
    main()
