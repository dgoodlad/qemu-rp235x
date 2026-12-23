#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Case 91 readback values and fail-stop controls."""
import argparse
import copy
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
    base = json.loads((runner.HERE / "manifest-a2-dma-cpu-ns-raw-r2.json").read_text())
    records = []
    # Two positive upper-field witnesses, seven boundary discriminators and
    # four independent wrong-reference controls. Fixed once, no retry loop.
    controls = [(0, 1, None, None), (0, 2, None, None),
                (0, 3, 0, 0), (0, 4, 0, 0), (0, 5, 1, 0),
                (0, 6, 1, 0), (0, 7, 7, 7), (0, 8, 1, 0), (0, 9, 1, 0),
                (1, 0, 1, 0), (2, 0, 2, 1), (3, 0, 3, 2), (4, 0, 5, 4)]
    for reference, readback, stage, completed in controls:
        name = f"reference-{reference}-readback-{readback}"
        path = args.output.resolve() / name
        path.mkdir(parents=True, exist_ok=True)
        elf = path / "case91.elf"
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DREFERENCE_MODE={reference}", f"-DREADBACK_MODE={readback}",
            f"-Wl,-T,{runner.HERE / 'dma-cpu-ns.ld'}",
            str(runner.HERE / "dma-cpu-ns-raw-r2.S"),
            str(runner.HERE / "dma-cpu-ns-raw-r2.c"), "-o", str(elf)], check=True)
        symbols = subprocess.check_output(["arm-none-eabi-nm", "-n", str(elf)], text=True)
        stop = next(int(line.split()[0], 16) for line in symbols.splitlines()
                    if line.split()[-1] == "completed_thread_stop")
        manifest = copy.deepcopy(base)
        manifest["test_only"] = {"reference_mode": reference, "readback_mode": readback}
        manifest["cases"]["91"]["terminal_pcs"] = [stop, stop + 2]
        manifest_path = path / "manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
        output = path / "result.json"
        invocation = SimpleNamespace(case=91, manifest=manifest_path,
                                     guests=path, qemu=args.qemu.resolve(),
                                     rom=args.rom.resolve(), output=output)
        try:
            runner.run_case(invocation, manifest)
        except ValueError as error:
            runner.require(stage is not None and
                           str(error) == "blocked/failed/incomplete execution",
                           f"unexpected rejection: {error}")
        else:
            runner.require(stage is None, "negative control accepted")
        record = json.loads(output.read_text())
        runner.require(record["qemu_exitcode"] in (0, -15) and "error" not in record,
                       "clean observation/teardown")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        if stage is None:
            upper = 0x10000 if readback == 1 else 0xffff0000
            for core, diagnostic in enumerate(record["diagnostic_memory"]):
                shift = core * 8
                for index in range(16):
                    if index in (4, 8, 12):
                        runner.require(diagnostic[index] == 0, "unused diagnostic slot")
                    else:
                        runner.require(diagnostic[index] & 0xffff == 0 and
                                       diagnostic[index] & upper == upper,
                                       "latest raw IRQ snapshots retain upper witness")
                for index, value in enumerate((3, 1, 0, 2, 0, 0, 0)):
                    actual, history, secure = diagnostic[16 + index * 3:19 + index * 3]
                    runner.require(actual == history and actual & 0xffff == value << shift,
                                   "raw acquisition equality and defined NS result")
                    if index in (2, 4):
                        runner.require(actual == 0, "software store return is not masked")
                    else:
                        runner.require(actual & upper == upper, "actual NS upper witness")
                    pending = (15 if index < 2 else 14 if index < 4 else 12) << shift
                    runner.require(secure & 0xffff == pending and secure & upper == upper,
                                   "Secure raw retention and defined pending flags")
        else:
            runner.require(record["status"] == "timeout", "negative is not a completed pass")
            copies = 0 if readback in (3, 4) else 4
            expected = [0, 0, 91, 0, completed, completed, 0,
                        (1 << completed) - 1, stage,
                        12 if readback == 7 else 0, copies,
                        0x39ae5dec if readback == 7 else 0,
                        *([0] * 5), 0x2468ace0]
            runner.require(record["cores"][0] == expected,
                           "independent boundary/progress/copy/fault counters")
            runner.require(record["cores"][1] == [0, 1, 91, 0x13579bdf,
                           *([0] * 13), 0x2468ace0], "peer waits READY0")
            history = []
            for index, (user, value) in enumerate(((0, 3), (1, 1), (1, 0),
                                                  (0, 2), (0, 0), (1, 0), (0, 0)), 1):
                if index == 1 and readback in (8, 9):
                    value |= 0x8000 if readback == 8 else 0x10000
                history += ([user, 0, 0x20070000, value, 0, 0]
                            if index <= stage else [0] * 6)
            runner.require(record["memory_observations"] == [history, [0] * 42],
                           "actual NS context/history and untouched peer")
            diagnostic = record["diagnostic_memory"][0]
            if readback in (3, 4, 5, 6, 7):
                index, value = {3: (0, 0x8000), 4: (0, 0x8001), 5: (0, 0x800f),
                                6: (2, 0x8000), 7: (0, 0x8000)}[readback]
                runner.require(diagnostic[index] == value, "defined-bit corruption observed")
            if readback == 8:
                runner.require(diagnostic[16:19] == [0x8003, 0x8003, 15],
                               "NS defined-bit corruption acquired before rejection")
            if readback == 9:
                runner.require(diagnostic[16:19] == [3, 0x10003, 0],
                               "raw history mismatch rejected BEFORE projection/Secure read")
        records.append({"reference_mode": reference, "readback_mode": readback,
                        "expected_stage": stage, "record_sha256": runner.sha(output),
                        "elf_sha256": runner.sha(elf), "result": record})
        (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
        print(f"PASS {name}: {record['status']} {record['duration_seconds']:.6f}s", flush=True)
    print("PASS two reserved-upper witnesses and eleven discriminating fail-stops (host only)")


if __name__ == "__main__":
    main()
