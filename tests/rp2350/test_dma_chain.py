#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only controls for finite D02-C1 chain admission/reload/EN."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-chain.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    # Closed-form preceding completions from the 4x4 total-order table.
    for mode, phase, sources, targets, denied, previous in (
            (1, 1, 2, 2, 0, 0), (2, 9, 18, 8, 10, 8),
            (3, 0, 1, 1, 0, None), (4, 16, 32, 20, 12, 15)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=75", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-chain.c"), "-o", str(path / "case75.elf")], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=75, manifest=manifest_path,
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
        for core, words in enumerate(record["cores"]):
            last = [0, 0, 0, 0] if previous is None else [
                0x2000400c + core * 0x400, 0x20007018 + core * 0x400, 0,
                (0x95a713e1 + previous * 0x12345 + core * 0x01020304 +
                 2 * 0x0507090b) & 0xffffffff]
            runner.require(words == [0, core, 75, 0, phase, sources, targets,
                                     denied, *last, *([0] * 5), 0x2468ace0],
                           "both cores reject at predicted pair/repetition without fault")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_phase": phase,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS upward/componentwise/reload/EN reference rejections (host only)")


if __name__ == "__main__":
    main()
