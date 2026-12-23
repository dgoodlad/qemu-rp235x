#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only SRAM continuity/last-element/no-mirror rejection controls."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-map.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Independent first contradictions: crossing word-bank watermark;
    # last valid element; absent old mirror. First width1/read direction.
    for mode, progress in ((1, [0, 0, 0]), (2, [3, 3, 0]), (3, [5, 4, 1])):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        elf = path / "case72.elf"
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=72", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-map.c"), "-o", str(elf)], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=72, manifest=manifest_path,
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
        first, peer = record["cores"]
        runner.require(first[:7] == [0, 0, 72, 0, *progress] and
                       first[12:] == [0, 0, 0, 0, 0, 0x2468ace0],
                       "core0 rejected at derived phase, no CPU exception")
        runner.require(peer == [0, 1, 72, 0x13579bdf, *([0] * 13), 0x2468ace0],
                       "peer never admitted to shared edge windows")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_progress": progress,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS three SRAM map reference rejections at phases0/3/5 (host only)")


if __name__ == "__main__":
    main()
