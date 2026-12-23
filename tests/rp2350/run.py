#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Builds and runs guest programs in QEMU, and checks their results."""
import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MANIFEST = HERE / "manifest.json"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def qmp_command(stream, command, arguments=None):
    request = {"execute": command}
    if arguments is not None:
        request["arguments"] = arguments
    stream.write((json.dumps(request) + "\n").encode())
    while True:
        reply = json.loads(stream.readline())
        if "event" not in reply:
            require("return" in reply, f"QMP failure: {reply}")
            return reply["return"]


@contextmanager
def qemu_socket(path, process, deadline):
    """QEMU can create the socket path before it starts listening."""
    while True:
        require(process.poll() is None, f"QEMU exited before {path.name} connection")
        remaining = deadline - time.monotonic()
        require(remaining > 0, f"{path.name} connection deadline expired")
        with socket.socket(socket.AF_UNIX) as client:
            client.settimeout(min(1, remaining))
            try:
                client.connect(str(path))
            except (FileNotFoundError, ConnectionRefusedError):
                time.sleep(min(0.01, remaining))
                continue
            client.settimeout(1)
            yield client
            return


def qmp_registers(path, process, deadline):
    with qemu_socket(path, process, deadline) as qmp:
        with qmp.makefile("rwb", buffering=0) as stream:
            json.loads(stream.readline())
            qmp_command(stream, "qmp_capabilities")
            return qmp_command(stream, "human-monitor-command",
                               {"command-line": "info registers -a"})


def finish_process(process, result, log):
    """A mailbox cannot hide an abnormal backend exit, including at teardown."""
    process.terminate()
    process.wait(timeout=5)
    result["qemu_exitcode"] = process.returncode
    log.seek(0)
    result["log"] = log.read(8192)
    if process.returncode not in (0, -signal.SIGTERM):
        result["status"] = "failed"
        result.setdefault("error", f"QEMU exit after observation: {process.returncode}")


def tree_id():
    """Identify HEAD plus tracked diff and every untracked source file."""
    digest = hashlib.sha256()
    for command in (["rev-parse", "HEAD"], ["diff", "HEAD", "--binary"]):
        digest.update(subprocess.check_output(["git", *command], cwd=ROOT))
    files = subprocess.check_output(
        ["git", "ls-files", "--others", "--exclude-standard", "-z"], cwd=ROOT)
    for filename in sorted(files.split(b"\0")):
        if filename:
            digest.update(filename + b"\0")
            digest.update((ROOT / filename.decode()).read_bytes())
    return digest.hexdigest()


def stall_pcs(guest, number):
    symbols = {parts[2]: int(parts[0], 16) for line in
               subprocess.check_output(["arm-none-eabi-nm", str(guest)],
                                       text=True).splitlines()
               if len(parts := line.split()) == 3}
    return [symbols["probe_panic" if number == 10 else "probe_rcp"],
            symbols["probe_rcp"]]


def validate(result, manifest, guests=ROOT / "build/rp2350", manifest_path=MANIFEST):
    require(result["schema"] == 1, "result schema")
    require(result["backend"] == "qemu", "unknown backend")
    require(result["status"] == "completed", "blocked/failed/incomplete execution")
    require("error" not in result, "execution or observation error")
    case = manifest["cases"][str(result["case_number"])]
    require(result["case_id"] == case["id"], "case identity")
    require(result["cores"] == case["cores"], "public values/faults/canaries/core identity")
    if "memory_observations" in case:
        require(result.get("memory_observations") ==
                [block["words"] for block in case["memory_observations"]],
                "ordered phase/configuration/frame observations")
    if "diagnostic_memory" in case:
        blocks = result.get("diagnostic_memory")
        require(type(blocks) is list and len(blocks) == len(case["diagnostic_memory"]),
                "diagnostic memory blocks")
        for block, definition in zip(blocks, case["diagnostic_memory"]):
            require(type(block) is list and len(block) == definition["word_count"] and
                    all(type(word) is int and 0 <= word <= 0xffffffff for word in block),
                    "diagnostic memory u32 shape (not a value oracle)")
    code = result.get("qemu_exitcode")
    require(type(code) is int and code in (0, -signal.SIGTERM), "QEMU exit after observation")
    provenance = result["provenance"]
    require(provenance["upstream"] == manifest["upstream"], "upstream pin")
    require(provenance["rom_sha256"] == manifest["rom_sha256"], "ROM pin")
    require(provenance["manifest_sha256"] == sha(manifest_path), "manifest identity")
    for key in ("guest_sha256", "tree_sha256", "harness_sha256", "qemu_sha256"):
        value = provenance[key]
        require(isinstance(value, str) and len(value) == 64 and
                all(c in "0123456789abcdef" for c in value), f"missing {key}")
    for key in ("tools", "reset_recipe", "initial_state", "clock_recipe"):
        require(isinstance(provenance[key], str) and provenance[key].strip(), key)
    for key in ("sdk", "rom_source", "datasheet_sha256"):
        require(provenance[key] == manifest[key], f"source pin {key}")
    require(provenance["flash_configuration"] == case.get("flash_configuration",
            "not accessed; physical part unidentified"), "flash provenance")
    if "flash_sha256" in case:
        require(provenance["flash_sha256"] == case["flash_sha256"], "flash image pin")
    require(provenance["initial_state"] == case.get("initial_state",
            "RAM bootstrap; salts invalid; no ROM execution"),
            "initial state not qualified")
    require(result["duration_seconds"] > 0 and
            result["duration_seconds"] <= case["timeout_seconds"], "deadline")
    profile = manifest.get("silicon_profile", "a4-control")
    require(provenance.get("silicon_profile", "a4-control") == profile,
            "silicon profile provenance")
    if "silicon_profile" in manifest:
        require(result.get("model_silicon_profile") == profile,
                "actual selected silicon profile")
    require(provenance["qemu_sha256"] and provenance["scheduling"] ==
            "single-threaded TCG; icount shift=0,sleep=off", "QEMU configuration")
    require(result["model_probe"] == {
        "master": 2, "kind": "test-initiator-not-channel-engine",
        "packed": manifest["dma_probe"][str(result["case_number"])]},
        "DMA-origin identity/security/privilege probe")
    if "terminal_pcs" in case:
        terminal = result["model_terminal"]
        require(len(terminal["pcs"]) == 2 and
                all(pc in case["terminal_pcs"] for pc in terminal["pcs"]) and
                terminal["ipsrs"] == [0, 0] and
                terminal["secure_privileged_threads"] == 2,
                "both completed Secure privileged Thread loops")
    if result["case_number"] in (9, 10):
        guest = guests / f"case{result['case_number']}.elf"
        require(sha(guest) == provenance["guest_sha256"], "stall guest identity")
        expected = stall_pcs(guest, result["case_number"])
        stall = result["model_stall_probe"]
        require(stall["expected_pcs"] == expected and
                isinstance(stall["pcs"], list) and len(stall["pcs"]) == 2 and
                all(isinstance(row, list) and len(row) == 2 and
                    all(type(pc) is int for pc in row) for row in stall["pcs"]) and
                stall["pcs"] == [expected] * 2,
                "RCP did not remain at both stalled instructions")


def build_guests(out):
    out.mkdir(parents=True, exist_ok=True)
    image = bytearray(b"\xff" * (4 * 1024 * 1024))
    struct.pack_into("<I", image, 0, 0x10234567)
    struct.pack_into("<I", image, 4096, 0x89abcdef)
    (out / "qmi-flash.bin").write_bytes(image)
    for number in (1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 14, 15, 16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28, 30, 32, 35, 36, 37, 39, 41, 42, 43, 44, 45, 48, 51, 52, 53, 62, 63, 64, 65, 66):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DCASE={number}",
            f"-Wl,-T,{HERE / ('isolation.ld' if number == 53 else 'guest.ld')}",
            str(HERE / "start.S"), str(HERE / "guest.c"),
            "-o", str(out / f"case{number}.elf")], check=True)
    for number in (6, 12, 13, 21, 29, 31, 33, 34, 38, 40):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-nostdlib",
            f"-DCASE={number}", f"-Wl,-T,{HERE / 'nsacr-control.ld'}",
            str(HERE / "nsacr-control.S"),
            "-o", str(out / f"case{number}.elf")], check=True)
    for number in (46, 47):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-nostdlib",
            f"-DCASE={number}", f"-Wl,-T,{HERE / 'isolation.ld'}",
            str(HERE / "isolation.S"),
            "-o", str(out / f"case{number}.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-nostdlib",
        f"-Wl,-T,{HERE / 'isolation.ld'}",
        str(HERE / "reset-permission.S"), "-o", str(out / "case49.elf")],
        check=True)
    for number in (50, 55):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DCASE={number}", f"-Wl,-T,{HERE / 'guest.ld'}",
            str(HERE / "start.S"), str(HERE / "rcp-reset.c"),
            "-o", str(out / f"case{number}.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=67", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-reset.c"),
        "-o", str(out / "case67.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        f"-Wl,-T,{HERE / 'fetch-normal.ld'}", str(HERE / "fetch-normal.S"),
        str(HERE / "fetch-normal.c"), "-o", str(out / "case68.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=69", f"-Wl,-T,{HERE / 'fifo-wake.ld'}",
        str(HERE / "start.S"), str(HERE / "fifo-wake.c"),
        "-o", str(out / "case69.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=70", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-address.c"),
        "-o", str(out / "case70.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=71", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-boundary.c"),
        "-o", str(out / "case71.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=72", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-map.c"),
        "-o", str(out / "case72.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=73", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-irq-state.c"),
        "-o", str(out / "case73.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=74", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-ring.c"),
        "-o", str(out / "case74.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=75", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-chain.c"),
        "-o", str(out / "case75.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=76", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-chain-busy.c"),
        "-o", str(out / "case76.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=77", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-ring-field.c"),
        "-o", str(out / "case77.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=78", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-irq-origin.c"),
        "-o", str(out / "case78.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=79", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-irq-force.c"),
        "-o", str(out / "case79.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=80", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-register-access.c"),
        "-o", str(out / "case80.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=81", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-irq-force-observe.c"),
        "-o", str(out / "case81.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=82", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-alias-lock.c"),
        "-o", str(out / "case82.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=83", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-cpu-user.c"),
        "-o", str(out / "case83.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=84", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-mpu-delegate.c"),
        "-o", str(out / "case84.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=85", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-mpu-hide.c"),
        "-o", str(out / "case85.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=86", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns.c"),
        "-o", str(out / "case86.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=87", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-mpu.c"),
        "-o", str(out / "case87.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=88", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-mpu-order.c"),
        "-o", str(out / "case88.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=89", f"-Wl,-T,{HERE / 'guest.ld'}",
        str(HERE / "start.S"), str(HERE / "dma-mpu-default.c"),
        "-o", str(out / "case89.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=90", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-irq.c"),
        "-o", str(out / "case90.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=91", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-raw.c"),
        "-o", str(out / "case91.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=92", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-timer.c"),
        "-o", str(out / "case92.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=93", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-delegate.c"),
        "-o", str(out / "case93.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=94", f"-Wl,-T,{HERE / 'dma-cpu-ns.ld'}",
        str(HERE / "dma-cpu-ns.S"), str(HERE / "dma-cpu-ns-hide.c"),
        "-o", str(out / "case94.elf")], check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
        "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
        "-DCASE=54", f"-Wl,-T,{HERE / 'isolation.ld'}",
        str(HERE / "start.S"), str(HERE / "dcp-control.c"),
        str(HERE / "dcp-control.S"), "-o", str(out / "case54.elf")], check=True)
    for number in (56, 57, 58, 59):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DCASE={number}", f"-Wl,-T,{HERE / 'isolation.ld'}",
            str(HERE / "start.S"), str(HERE / "endpoint-policy.c"),
            "-o", str(out / f"case{number}.elf")], check=True)
    for number in (60, 61):
        subprocess.run([
            "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
            "-ffreestanding", "-fno-builtin", "-Os", "-g", "-nostdlib",
            f"-DCASE={number}", f"-Wl,-T,{HERE / 'isolation.ld'}",
            str(HERE / "start.S"), str(HERE / "gpioc-input.c"),
            str(HERE / "gpioc-input.S"), "-o", str(out / f"case{number}.elf")],
            check=True)
    subprocess.run([
        "arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-nostdlib",
        f"-Wl,-T,{HERE / 'guest.ld'}", str(HERE / "start.S"),
        str(HERE / "dcp-observe.S"), "-o", str(out / "dcp-observe.elf")],
        check=True)


def run_case(args, manifest):
    case = manifest["cases"][str(args.case)]
    manifest_path = getattr(args, "manifest", MANIFEST)
    profile = manifest.get("silicon_profile", "a4-control")
    require(profile in ("a2", "a4-control"), "unsupported silicon profile")
    require(sha(args.rom) == manifest["rom_sha256"], "unidentified ROM")
    subprocess.run(["git", "merge-base", "--is-ancestor", manifest["upstream"],
                    "HEAD"], cwd=ROOT, check=True)
    guest = args.guests / f"case{args.case}.elf"
    provenance = {
        "upstream": manifest["upstream"],
        "tree_sha256": tree_id(), "harness_sha256": sha(__file__),
        "guest_sha256": sha(guest), "rom_sha256": sha(args.rom),
        "manifest_sha256": sha(manifest_path), "qemu_sha256": sha(args.qemu),
        "sdk": manifest["sdk"], "rom_source": manifest["rom_source"],
        "silicon_profile": profile,
        "execution_profile": "accurate",
        "datasheet_sha256": manifest["datasheet_sha256"],
        "flash_configuration": "not accessed; physical part unidentified",
        "tools": subprocess.check_output(["arm-none-eabi-gcc", "--version"],
                                          text=True).splitlines()[0],
        "reset_recipe": "QEMU fresh process; both cores reset to RAM vector 0x20000000",
        "clock_recipe": "nominal 12MHz initially; fixture ROSC and reference "
                        "dividers propagate clock periods; no physical timing claim",
        "initial_state": "RAM bootstrap; salts invalid; no ROM execution",
        "scheduling": "single-threaded TCG; icount shift=0,sleep=off",
    }
    result = {"schema": 1, "case_number": args.case, "case_id": case["id"],
              "backend": "qemu", "status": "failed", "provenance": provenance,
              "cores": [], "duration_seconds": 0}
    with tempfile.TemporaryDirectory(prefix="rp2350-") as temp:
        path = Path(temp)
        with (path / "qemu.log").open("w+") as log:
            command = [str(args.qemu), "-M",
                       f"rp2350,silicon-profile={profile},"
                       "quick-mode=off", "-accel",
                       "tcg,thread=single", "-icount", "shift=0,sleep=off",
                       "-display", "none", "-serial", "none", "-monitor", "none",
                       "-kernel", str(guest), "-bios", str(args.rom),
                       "-qmp", f"unix:{path / 'qmp'},server=on,wait=off",
                       "-qtest", f"unix:{path / 'qtest'},server=on,wait=off",
                       "-qtest-log", "/dev/null"]
            if args.case in (19, 56, 57, 58, 59):
                command += ["-global", "rp2350-otp.synthetic-fixture=on"]
                provenance["initial_state"] += "; synthetic OTP fixture v1 (not silicon)"
            if args.case == 32:
                provenance["reset_recipe"] += "; QMP global system_reset after guest " \
                    "ready flag; not RP2350 core-only SYSRESETREQ"
            if args.case in (28, 29, 60):
                command[2] += ",digital-inputs=0x9400800184218142"
                provenance["initial_state"] += "; digital inputs 9400800184218142 (not physical pins)"
            if args.case in (30, 31, 34):
                image = args.guests / "qmi-flash.bin"
                require(sha(image) == case["flash_sha256"], "flash image pin")
                provenance["flash_sha256"] = sha(image)
                provenance["flash_configuration"] = case["flash_configuration"]
                command += ["-drive", f"if=none,id=flash,format=raw,readonly=on,file={image}",
                            "-device", "w25q32,bus=qmi0,drive=flash"]
            started = time.monotonic()
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = started + case["timeout_seconds"]
                with qemu_socket(path / "qtest", process, deadline) as client:
                    stream = client.makefile("rwb", buffering=0)
                    reset_requested = False
                    while time.monotonic() < deadline:
                        cores = []
                        for core in (0, 1):
                            stream.write(f"read {0x20001000 + core * 256:#x} 72\n".encode())
                            reply = stream.readline().decode().strip()
                            require(reply.startswith("OK 0x"), f"qtest: {reply}")
                            cores.append(list(struct.unpack("<18I", bytes.fromhex(reply[5:]))))
                        result["cores"] = cores
                        if all(c[0] == 0x434f4d50 for c in cores):
                            result["status"] = "completed"
                            break
                        if args.case == 32 and not reset_requested:
                            stream.write(b"read 0x20001400 4\n")
                            reply = stream.readline().decode().strip()
                            require(reply.startswith("OK 0x"), f"qtest: {reply}")
                            if reply == "OK 0x32f0f132":
                                with qemu_socket(path / "qmp", process, deadline) as qmp:
                                    with qmp.makefile("rwb", buffering=0) as reset_stream:
                                        json.loads(reset_stream.readline())
                                        qmp_command(reset_stream, "qmp_capabilities")
                                        qmp_command(reset_stream, "system_reset")
                                reset_requested = True
                        require(process.poll() is None, "QEMU stopped before completion")
                        time.sleep(0.01)
                    else:
                        result["status"] = "timeout"
                    if (result["status"] == "completed" or
                            case.get("capture_memory_on_failure", False)):
                        for kind in ("memory_observations", "diagnostic_memory"):
                            if kind not in case:
                                continue
                            result[kind] = []
                            for block in case[kind]:
                                count = (len(block["words"]) if kind == "memory_observations"
                                         else block["word_count"])
                                stream.write(f"read {block['address']:#x} {count * 4}\n".encode())
                                reply = stream.readline().decode().strip()
                                require(reply.startswith("OK 0x"), f"qtest: {reply}")
                                result[kind].append(list(struct.unpack(
                                    f"<{count}I", bytes.fromhex(reply[5:]))))
                if result["status"] == "completed":
                    with qemu_socket(path / "qmp", process, deadline) as qmp:
                        stream = qmp.makefile("rwb", buffering=0)
                        json.loads(stream.readline())
                        qmp_command(stream, "qmp_capabilities")
                        result["model_execution_profile"] = qmp_command(
                            stream, "qom-get", {"path": "/machine",
                                                "property": "execution-profile"})
                        require(result["model_execution_profile"] == "accurate",
                                "the model is not in its accurate profile")
                        result["model_silicon_profile"] = qmp_command(
                            stream, "qom-get", {"path": "/machine",
                                                "property": "silicon-profile"})
                        packed = qmp_command(stream, "qom-get", {
                            "path": "/machine", "property": "dma-probe"})
                        result["model_probe"] = {
                            "master": 2, "kind": "test-initiator-not-channel-engine",
                            "packed": hex(packed)}
                        if "terminal_pcs" in case:
                            registers = qmp_command(stream, "human-monitor-command",
                                                    {"command-line": "info registers -a"})
                            result["model_terminal"] = {
                                "pcs": [int(v, 16) for v in re.findall(
                                    r"R15=([0-9a-fA-F]+)", registers)],
                                "ipsrs": [int(v, 16) & 0x1ff for v in re.findall(
                                    r"XPSR=([0-9a-fA-F]+)", registers)],
                                "secure_privileged_threads": len(re.findall(
                                    r"XPSR=.* T S priv-thread", registers))}
                        if args.case in (9, 10):
                            expected = stall_pcs(guest, args.case)
                            snapshots = []
                            for _ in range(2):
                                time.sleep(0.02)
                                registers = qmp_command(stream,
                                    "human-monitor-command", {
                                        "command-line": "info registers -a"})
                                snapshots.append([int(pc, 16) for pc in
                                                  re.findall(r"R15=([0-9a-fA-F]+)",
                                                             registers)])
                            result["model_stall_probe"] = {
                                "expected_pcs": expected, "pcs": snapshots}
                            require(snapshots == [expected] * 2,
                                    "RCP did not reach/remain at stalled instructions")
            except (ValueError, OSError) as exc:
                result["status"] = "failed"
                result["error"] = str(exc)
            finally:
                finish_process(process, result, log)
                result["duration_seconds"] = time.monotonic() - started
    require(tree_id() == provenance["tree_sha256"], "source changed during run")
    require(sha(guest) == provenance["guest_sha256"] and
            sha(args.rom) == provenance["rom_sha256"] and
            sha(args.qemu) == provenance["qemu_sha256"], "input changed during run")
    if args.case in (30, 31, 34):
        require(sha(image) == provenance["flash_sha256"], "flash changed during run")
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    validate(result, manifest, args.guests, manifest_path)
    print(f"PASS {case['id']} (emulator only)")


def run_boot(args, manifest):
    """Observe a fixed standalone image reached through the unchanged ROM."""
    profile = "cpu1_boot_diagnostic" if args.cpu1 else "boot_diagnostic"
    if args.relaunch:
        profile = "relaunch_boot_diagnostic"
    if args.rust:
        profile = "rust_boot_diagnostic"
    if args.dma:
        profile = "dma_boot_diagnostic"
    if args.sdk:
        profile = "sdk_boot_diagnostic"
    if args.reset:
        profile = "reset_boot_diagnostic"
    if args.gateway:
        profile = "gateway_boot_diagnostic"
    if args.gateway_unprivileged:
        profile = "gateway_unprivileged_boot_diagnostic"
    if args.gateway_invalid_entry:
        profile = "gateway_invalid_entry_boot_diagnostic"
    diagnostic = manifest[profile]
    expected = [int(word, 0) for word in diagnostic["mailbox_words"]]
    require(sha(args.rom) == manifest["rom_sha256"], "unidentified ROM")
    require(sha(args.image) == diagnostic["image_sha256"],
            "unidentified standalone flash image")
    provenance = {"tree_sha256": tree_id(), "qemu_sha256": sha(args.qemu),
                  "rom_sha256": sha(args.rom), "image_sha256": sha(args.image),
                  "manifest_sha256": sha(MANIFEST), "harness_sha256": sha(__file__),
                  "upstream": manifest["upstream"], "sdk": manifest["sdk"],
                  "reset_recipe": "fresh process; real ROM vectors; no -kernel",
                  "initial_state": "synthetic OTP v1; digital inputs0800000000000000",
                  "scheduling": "seed2350; single TCG; icount shift0,sleepoff"}
    result = {"kind": "standalone-arm-flash-boot", "backend": "qemu",
              "profile": profile, "status": "failed", "provenance": provenance,
              "mailbox": None, "mailbox_words": []}
    with tempfile.TemporaryDirectory(prefix="rp2350-boot-") as temp:
        path = Path(temp)
        with (path / "qemu.log").open("w+") as log:
            command = [str(args.qemu), "-M",
                       "rp2350,digital-inputs=0x0800000000000000",
                       "-global", "rp2350-otp.synthetic-fixture=on", "-seed", "2350",
                       "-accel", "tcg,thread=single", "-icount", "shift=0,sleep=off",
                       "-display", "none", "-serial", "none", "-monitor", "none",
                       "-bios", str(args.rom),
                       "-drive", f"if=none,id=flash,format=raw,readonly=on,file={args.image}",
                       "-device", "w25q32rv-jq-ro,bus=qmi0,drive=flash",
                       "-qmp", f"unix:{path / 'qmp'},server=on,wait=off",
                       "-qtest", f"unix:{path / 'qtest'},server=on,wait=off",
                       "-qtest-log", "/dev/null"]
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + diagnostic.get("timeout_seconds", 10)
                with qemu_socket(path / "qtest", process, deadline) as client:
                    with client.makefile("rwb", buffering=0) as stream:
                        while time.monotonic() < deadline:
                            stream.write(f"read 0x2007f000 {len(expected) * 4}\n".encode())
                            reply = stream.readline().decode().strip()
                            require(reply.startswith("OK 0x"), f"qtest: {reply}")
                            words = list(struct.unpack(f"<{len(expected)}I",
                                                       bytes.fromhex(reply[5:])))
                            result["mailbox_words"] = words
                            result["mailbox"] = words[0]
                            if words == expected:
                                break
                            require(process.poll() is None, "ROM stopped before firmware")
                            time.sleep(0.01)
                        else:
                            raise ValueError("standalone firmware mailbox timeout")
                registers = qmp_registers(path / "qmp", process, deadline)
                pcs = [int(pc, 16) for pc in re.findall(r"R15=([0-9a-fA-F]+)", registers)]
                require(len(pcs) == 2 and all(
                    not allowed or pc in [int(value, 0) for value in allowed]
                    for pc, allowed in zip(pcs, diagnostic["wait_pcs"])),
                    "core did not remain in its pinned firmware wait loop")
                result["pcs"] = pcs
                result["status"] = "completed"
            except (ValueError, OSError) as exc:
                result["error"] = str(exc)
                if process.poll() is None:
                    try:
                        result["failure_registers"] = qmp_registers(path / "qmp", process, deadline)
                    except (ValueError, OSError) as inspection:
                        result["inspection_error"] = str(inspection)
            finally:
                finish_process(process, result, log)
    require(tree_id() == provenance["tree_sha256"] and
            sha(args.qemu) == provenance["qemu_sha256"] and
            sha(args.rom) == provenance["rom_sha256"] and
            sha(args.image) == provenance["image_sha256"], "boot input changed")
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    require(result["status"] == "completed", result.get("error", "boot failed"))
    print(f"PASS unchanged-ROM {profile} (software only; profile-specific scope)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    build = sub.add_parser("build-guests")
    build.add_argument("--output", type=Path, default=ROOT / "build/rp2350")
    run = sub.add_parser("run-case")
    run.add_argument("--manifest", type=Path, default=MANIFEST,
                     help="manifest to use instead of manifest.json")
    run.add_argument("--case", type=int, choices=range(1, 95), required=True)
    run.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-system-arm")
    run.add_argument("--guests", type=Path, default=ROOT / "build/rp2350")
    run.add_argument("--rom", type=Path, required=True)
    run.add_argument("--output", type=Path, required=True)
    boot = sub.add_parser("run-boot")
    boot.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-system-arm")
    boot.add_argument("--rom", type=Path, required=True)
    boot.add_argument("--image", type=Path, required=True)
    profile = boot.add_mutually_exclusive_group()
    profile.add_argument("--cpu1", action="store_true", help="require ROM FIFO CPU1 launch image")
    profile.add_argument("--relaunch", action="store_true", help="require CPU1 relaunch after PSM.FRCE_OFF without a new salt")
    profile.add_argument("--rust", action="store_true", help="require standalone Rust startup image")
    profile.add_argument("--dma", action="store_true", help="require flash DMA isolation image")
    profile.add_argument("--sdk", action="store_true", help="require normal pinned Pico SDK startup image")
    profile.add_argument("--reset", action="store_true", help="require ROM watchdog reboot and CPU1 relaunch image")
    profile.add_argument("--gateway", action="store_true", help="require actual ROM NSC permission and buffer validation image")
    profile.add_argument("--gateway-unprivileged", action="store_true", help="require actual ROM NSC calls from unprivileged NS Thread")
    profile.add_argument("--gateway-invalid-entry", action="store_true", help="require real ROM invalid NSC entry and fault recovery image")
    boot.add_argument("--output", type=Path, required=True)
    check = sub.add_parser("check-result")
    check.add_argument("result", type=Path)
    check.add_argument("--manifest", type=Path, default=MANIFEST,
                       help="manifest to use instead of manifest.json")
    check.add_argument("--guests", type=Path, default=ROOT / "build/rp2350")
    args = parser.parse_args()
    manifest_path = getattr(args, "manifest", MANIFEST)
    try:
        manifest = json.loads(manifest_path.read_text())
        if args.command == "build-guests":
            build_guests(args.output)
        elif args.command == "run-case":
            run_case(args, manifest)
        elif args.command == "run-boot":
            run_boot(args, manifest)
        else:
            validate(json.loads(args.result.read_text()), manifest, args.guests, manifest_path)
            print("PASS result matches its manifest")
    except (ValueError, KeyError, TypeError, OSError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"FAIL: {exc}\n")


if __name__ == "__main__":
    main()
