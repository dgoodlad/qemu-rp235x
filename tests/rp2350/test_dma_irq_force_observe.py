#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check first-mismatch capture with distinct injected observations, not causes."""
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
    manifest_path = runner.HERE / "manifest-a2-dma-irq-force-observe.json"
    manifest = json.loads(manifest_path.read_text())
    positive = manifest["cases"]["81"]
    records = []
    # Independent first index/address/expected/actual, including raw and classes.
    controls = ((1, 0, 0x50000404, 0, 16, 1),
                (2, 1, 0x50000408, 16, 0, 6),
                (3, 4, 0x50000418, 0, 16, 48),
                (4, 2, 0x5000040c, 0, 16, 4),
                (6, 12, 0x50000400, 0, 16, 4096),
                (7, 0xffffffff, 0, 0, 0, 8192),
                (8, 0xffffffff, 0, 0, 0, 16384),
                (5, 0xffffffff, 0, 0, 0, 0))
    for mode, index, address, expected, actual, mask in controls:
        path = args.output.resolve() / f"observation-control-{mode}"
        path.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            "-DCASE=81", f"-DOBSERVATION_CONTROL={mode}",
            f"-Wl,-T,{runner.HERE / 'guest.ld'}", str(runner.HERE / "start.S"),
            str(runner.HERE / "dma-irq-force-observe.c"),
            "-o", str(path / "case81.elf")], check=True)
        output = path / "result.json"
        contract, contract_path = manifest, manifest_path
        if not mask:
            # The benign extra instruction moves this control's terminal loop.
            symbols = {parts[2]: int(parts[0], 16) for line in
                       subprocess.check_output(["arm-none-eabi-nm", str(path / "case81.elf")],
                                               text=True).splitlines()
                       if len(parts := line.split()) == 3}
            pc = symbols["completed_thread_stop"]
            contract = copy.deepcopy(manifest)
            contract["cases"]["81"]["terminal_pcs"] = [pc, pc + 2]
            contract_path = path / "manifest-control.json"
            contract_path.write_text(json.dumps(contract, indent=2) + "\n")
        invocation = SimpleNamespace(case=81, manifest=contract_path,
                                     guests=path, qemu=args.qemu.resolve(),
                                     rom=args.rom.resolve(), output=output)
        try:
            runner.run_case(invocation, contract)
        except ValueError as error:
            runner.require(mask and str(error) == "blocked/failed/incomplete execution",
                           f"unexpected rejection: {error}")
        else:
            runner.require(not mask, "mismatch was accepted")
        record = json.loads(output.read_text())
        runner.require(record["status"] == ("timeout" if mask else "completed") and
                       record["qemu_exitcode"] in (0, -15) and
                       "error" not in record, "clean diagnostic observation")
        observations = copy.deepcopy([b["words"] for b in positive["memory_observations"]])
        cores = copy.deepcopy(positive["cores"])
        if mask:
            o = observations[0]
            o[5:9] = [index, address, expected, actual]
            o[70] = mask
            if mode == 1:
                o[28] = 16
            elif mode == 2:
                o[29:31] = [0, 0]
            elif mode == 3:
                o[32:34] = [16, 16]
            elif mode == 4:
                o[18] = 0
            elif mode == 6:
                o[9] = 16
            elif mode == 7:
                o[56] = 0
            elif mode == 8:
                o[48] = 1
            observations[1] = [0] * 72
            cores[0] = [0, 0, 81, 0, 0, 1, 0, 0, 1, mask, address, actual,
                        0, 0, 0, 0, 0, 0x2468ace0]
            cores[1] = [0, 1, 81, 0x13579bdf, *([0] * 13), 0x2468ace0]
        runner.require(record["cores"] == cores, "classified fail-stop/peer gate")
        runner.require(record["memory_observations"] == observations,
                       "complete committed bank/raw/config/guard record before cleanup")
        runner.require("ERROR: AddressSanitizer" not in record["log"] and
                       "runtime error:" not in record["log"], "sanitizer")
        records.append({"host_only_observation_control": mode,
                        "expected_classification": mask, "expected_first_index": index,
                        "record_sha256": runner.sha(output), "result": record})
    (args.output / "summary.json").write_text(json.dumps(records, indent=2) + "\n")
    print("PASS seven distinct first-observation failures and benign control (host only)")


if __name__ == "__main__":
    main()
