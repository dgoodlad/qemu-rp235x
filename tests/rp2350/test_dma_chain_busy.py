#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Expected-only D02-C2 live-count, busy-chain and fresh-reload controls."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-chain-busy.json"
    manifest = json.loads(manifest_path.read_text())
    records = []
    for mode, stage in ((1, 1), (2, 2), (3, 4)):
        path = args.output.resolve() / f"wrong-reference-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=76", f"-DREFERENCE_MODE={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-chain-busy.c"), "-o", str(path / "case76.elf")], check=True)
        output = path / "result.json"
        invocation = SimpleNamespace(case=76, manifest=manifest_path,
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
        values = [stage, 0, 0, 0, 0, 0, 0, 0] if mode == 1 else [
            stage, 5, 13, 5, 0, 0, 0, 0]
        for core, words in enumerate(record["cores"]):
            runner.require(words == [0, core, 76, 0, *values,
                                     *([0] * 5), 0x2468ace0],
                           "both cores reject at the independently predicted stage without fault")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_reference_mode": mode,
                        "expected_stage": stage,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS live-count/busy-chain/fresh-reload reference rejections (host only)")


if __name__ == "__main__":
    main()
