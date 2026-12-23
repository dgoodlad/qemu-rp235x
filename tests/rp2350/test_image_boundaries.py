#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Finite host-image loading checks; CPUs stay stopped, no silicon evidence."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--case", action="append", help="Run only these labels")
    args = parser.parse_args()
    qemu = args.qemu.resolve()
    records = []
    report = {"qemu_sha256": hashlib.sha256(qemu.read_bytes()).hexdigest(),
              "harness_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              "launch_deadline_seconds": 5, "guest_instructions_run": False,
              "records": records}

    def launch(kind, label, path, reads, error=None, outcome=None, extra=()):
        command = [str(qemu), "-machine", "rp2350",
                   "-accel", "tcg,thread=single", "-S", "-nodefaults",
                   "-display", "none", "-monitor", "none", "-serial", "none",
                   "-qmp", "stdio"]
        if kind == "rom":
            command += ["-bios", str(path)]
        elif kind in ("ram", "elf"):
            command += ["-kernel", str(path)]
        else:
            command += ["-drive", f"if=none,id=f0,format=raw,readonly=on,file={path}",
                        "-device", "w25q32rv-jq-ro,bus=qmi0,drive=f0"]
        command += list(extra)
        requests = [{"execute": "qmp_capabilities"},
                    {"execute": "query-status"}]
        requests += [{"execute": "human-monitor-command", "arguments": {
            "command-line": f"xp /{len(expected) if expected is not None else 1}bx {address:#x}"}}
            for address, expected in reads]
        requests += [{"execute": "quit"}]
        for index, request in enumerate(requests):
            request["id"] = index
        record = {"kind": kind, "label": label, "command": command,
                  "expected_outcome": outcome or (
                      "clean-rejection" if error is not None else "stopped-data"),
                  "expected_reads": [{"address": address,
                                      "hex": value.hex() if value is not None else None}
                                     for address, value in reads],
                  "image_sha256": hashlib.sha256(path.read_bytes()).hexdigest()
                  if path.exists() else None,
                  "image_bytes": path.stat().st_size if path.exists() else None}
        records.append(record)
        try:
            result = subprocess.run(command, input="".join(
                json.dumps(request) + "\n" for request in requests),
                text=True, capture_output=True, timeout=5)
        except subprocess.TimeoutExpired as exc:
            record.update({"status": "timeout", "stdout": str(exc.stdout),
                           "stderr": str(exc.stderr)})
            args.output.write_text(json.dumps(report, indent=2) + "\n")
            raise
        record.update({"exitcode": result.returncode, "stdout": result.stdout,
                       "stderr": result.stderr})
        # Persist failures too. A signal, sanitizer report or timeout is not an
        # ordinary invalid-input rejection, even if its diagnostic also appears.
        args.output.write_text(json.dumps(report, indent=2) + "\n")
        assert "AddressSanitizer" not in result.stderr, record
        assert "LeakSanitizer" not in result.stderr, record
        assert "runtime error:" not in result.stderr, record
        if error is not None:
            assert result.returncode == 1 and error in result.stderr, record
            record["observed_outcome"] = "clean-rejection"
            return
        assert result.returncode == 0, record
        responses = [json.loads(line) for line in result.stdout.splitlines()]
        replies = {item["id"]: item for item in responses if "id" in item}
        assert set(replies) == set(range(len(requests))), record
        assert all("return" in reply for reply in replies.values()), record
        assert replies[1]["return"]["running"] is False, record
        for index, (address, expected) in enumerate(reads, 2):
            if expected is None:
                assert "Cannot access memory" in replies[index]["return"], record
                continue
            observed = bytes(int(value, 16) for value in re.findall(
                r"0x([0-9a-fA-F]{2})\b", replies[index]["return"]))
            assert observed == expected, (record, address, expected.hex())
        record["observed_outcome"] = outcome or "stopped-data"

    def check(kind, label, path, reads, error=None, outcome=None, extra=()):
        if args.case and label not in args.case:
            return
        try:
            launch(kind, label, path, reads, error, outcome, extra)
            records[-1]["validation"] = "passed"
        except (AssertionError, subprocess.TimeoutExpired) as exc:
            # Retain the failure, then continue independent controls. In
            # particular, a timeout/signal is never ordinary ELF rejection.
            records[-1]["validation"] = "failed"
            records[-1]["failure"] = type(exc).__name__
        args.output.write_text(json.dumps(report, indent=2) + "\n")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="rp2350-images-") as temp:
        path = Path(temp) / "image.bin"
        for kind, limit, base, sizes, diagnostic in (
                ("rom", 32768, 0, (0, 32767, 32768, 32769),
                 "ROM firmware must be a 32768-byte image"),
                ("ram", 0x82000, 0x20000000,
                 (0, 1, 0x81fff, 0x82000, 0x82001), "Could not load RAM fixture"),
                ("flash", 4194304, 0x1c000000,
                 (0, 4193792, 4193793, 4194303, 4194304, 4194305),
                 "requires 4194304 bytes")):
            for size in sizes:
                # Non-ELF, asymmetric endpoints distinguish truncation,
                # off-by-one sizes, address shifts and incorrect zero padding.
                image = bytearray([0xa6]) * size
                if size:
                    image[0] = 0x37
                    if size > 1:
                        image[-1] = 0xe9
                path.write_bytes(image)
                accepted = 0 < size <= limit if kind == "ram" else size == limit
                # QEMU block.c rounds file lengths UP to 512-byte sectors.
                # rv_realize checks this backend size, not host-file bytes.
                if kind == "flash":
                    accepted = limit - 512 < size <= limit
                reads = []
                if accepted:
                    width = min(8, size)
                    reads = [(base, bytes(image[:width])),
                             (base + size - width, bytes(image[-width:]))]
                    if kind == "ram" and size < limit:
                        reads += [(base + size, b"\0")]
                    if kind == "flash":
                        if size < limit:
                            reads += [(base + size, bytes(min(8, limit - size)))]
                        reads += [(base + limit, bytes(image[:8]))]
                check(kind, f"size-{size}", path, reads,
                      None if accepted else diagnostic)
            path.unlink()
            check(kind, "missing", path, [],
                  "No such file or directory" if kind == "flash" else diagnostic)

        # ELF32/LE/ARM: one PT_LOAD with an asymmetric file body followed by
        # eight zero-filled bytes. Neither ELF image is executed. Compare
        # literal expected bytes, not bytes read back from the model.
        for address in (0x20000010, 0x20081ff0):
            ident = b"\x7fELF\x01\x01\x01" + bytes(9)
            header = struct.pack("<16sHHIIIIIHHHHHH", ident, 2, 40, 1,
                                 address | 1, 52, 0, 0, 52, 32, 1, 0, 0, 0)
            segment = struct.pack("<IIIIIIII", 1, 0x100, address, address,
                                  8, 16, 5, 1)
            path.write_bytes((header + segment).ljust(0x100, b"\0") +
                             bytes.fromhex("9147e32a68bd05fc"))
            check("elf", f"load-{address:08x}", path,
                  [(address - 1, b"\0"),
                   (address, bytes.fromhex("9147e32a68bd05fc0000000000000000"))])

        def elf(segments, *, phoff=52, phnum=None, machine=40):
            header = struct.pack("<16sHHIIIIIHHHHHH",
                                 b"\x7fELF\x01\x01\x01" + bytes(9),
                                 2, machine, 1, 0x20001001, phoff, 0, 0,
                                 52, 32, len(segments) if phnum is None else phnum,
                                 0, 0, 0)
            table = b"".join(struct.pack("<IIIIIIII", 1, offset, address,
                                        address, filesz, memsz, 5, 1)
                             for address, offset, filesz, memsz in segments)
            return (header + table).ljust(0x100, b"\0") + bytes.fromhex(
                "9147e32a68bd05fc")

        # Fallback is a board contract, not universal malformed-ELF rejection.
        # These fail before registration, so the proposed ELF target stays zero.
        for label, image in (
                ("short-elf-header", b"\x7fELF\x01\x01\x01"),
                ("wrong-machine", elf([(0x20001000, 0x100, 8, 16)], machine=62)),
                ("short-ph-table", elf([], phnum=1)[:60]),
                ("ph-table-past-eof", elf([], phoff=0xfffffffc, phnum=1)),
                ("segment-offset-past-eof",
                 elf([(0x20001000, 0xffffffe0, 16, 16)])),
                ("segment-file-one-past-eof", elf([(0x20001000, 0x101, 8, 16)]))):
            path.write_bytes(image)
            check("elf", label, path, [(0x20000000, image[:16]),
                                      (0x20001000, bytes(16))],
                  outcome="raw-fallback")

        # Same field layout as the undersized-memory diagnostic, except memsz.
        path.write_bytes(elf([(0x20001000, 0x100, 8, 8)]))
        check("elf", "equal-file-memory-size", path,
              [(0x20000000, bytes(4)),
               (0x20001000, bytes.fromhex("9147e32a68bd05fc00000000"))],
              outcome="elf-placement")

        # A zero-length segment is explicitly ignored, not a raw fallback.
        path.write_bytes(elf([(0x20001000, 0xffffffff, 0, 0),
                              (0x20001020, 0x100, 8, 16)]))
        check("elf", "zero-segment-with-valid-peer", path,
              [(0x20000000, bytes(4)), (0x20001000, bytes(8)),
               (0x20001020, bytes.fromhex("9147e32a68bd05fc") + bytes(8))],
              outcome="elf-placement")

        # Zero file bytes need no mapped-file pointer, even with an out-of-file
        # offset. A nonempty BSS segment still registers its zero-filled memory.
        path.write_bytes(elf([(0x20001000, 0xffffffff, 0, 16),
                              (0x20001020, 0x100, 8, 16)]))
        check("elf", "zero-file-size-with-valid-peer", path,
              [(0x20000000, bytes(4)), (0x20000fff, bytes(18)),
               (0x20001020, bytes.fromhex("9147e32a68bd05fc") + bytes(8))],
              outcome="elf-placement")

        # Per-segment loading is not the raw 520KiB placement check. A crossing
        # segment retains only its mapped prefix; inaccessible suffix is not RAM.
        path.write_bytes(elf([(0x20081ffc, 0x100, 8, 16)]))
        check("elf", "segment-crosses-sram-end", path,
              [(0x20000000, bytes(4)), (0x20081ffb, b"\0"),
               (0x20081ffc, bytes.fromhex("9147e32a")), (0x20082000, None)],
              outcome="elf-mapped-prefix")

        # Earlier PT_LOAD registrations are not rolled back on a later failure.
        image = elf([(0x20001000, 0x100, 8, 16),
                     (0x20002000, 0x200, 8, 16)])
        path.write_bytes(image)
        check("elf", "partial-registration-then-fallback", path,
              [(0x20000000, image[:16]),
               (0x20001000, bytes.fromhex("9147e32a68bd05fc") + bytes(8)),
               (0x20002000, bytes(16))], outcome="partial-elf-plus-raw-fallback")
        path.write_bytes(elf([(0x20000080, 0x100, 8, 16),
                              (0x20002000, 0x200, 8, 16)]))
        check("elf", "partial-registration-fallback-overlap", path, [],
              "ROM regions are overlapping", outcome="deferred-overlap-rejection")

        path.write_bytes(elf([(0x20001000, 0x100, 8, 8),
                              (0x20001004, 0x100, 8, 8)]))
        check("elf", "file-backed-segments-overlap", path, [],
              "ROM regions are overlapping", outcome="deferred-overlap-rejection")
        path.write_bytes(elf([(0x20001000, 0x100, 8, 32),
                              (0x20001010, 0x108, 8, 8)]) +
                         bytes.fromhex("52d18a6fe43907bc"))
        check("elf", "overlapping-zero-fill-truncates", path,
              [(0x20000000, bytes(4)),
               (0x20001000, bytes.fromhex("9147e32a68bd05fc") + bytes(8) +
                bytes.fromhex("52d18a6fe43907bc") + bytes(8))],
              outcome="elf-zero-fill-truncation")

        rom = Path(temp) / "rom.bin"
        rom.write_bytes(bytes(32768))
        path.write_bytes(elf([(0x10, 0x100, 8, 16)]))
        check("elf", "segment-in-rom", path,
              [(0x10, bytes.fromhex("9147e32a68bd05fc") + bytes(8))],
              outcome="elf-placement")
        check("elf", "segment-overlaps-bios", path, [],
              "ROM regions are overlapping", outcome="deferred-overlap-rejection",
              extra=("-bios", str(rom)))

        # The two approved PT_LOAD guards return a negative ELF result before
        # registration. This board then succeeds through raw fallback, not a
        # universal malformed-ELF startup rejection. Keep original image bytes.
        for label, segment in (
                ("file-extent-u32-wrap", (0x20001000, 0xfffffff8, 16, 16)),
                ("file-size-exceeds-memory", (0x20001000, 0x100, 8, 4))):
            image = elf([segment])
            path.write_bytes(image)
            check("elf", label, path,
                  [(0x20000000, image[:16]), (0x20001000, bytes(16))],
                  outcome="raw-fallback")

        image = elf([(0x20001000, 0x100, 8, 16),
                     (0x20002000, 0x100, 8, 4)])
        path.write_bytes(image)
        check("elf", "partial-registration-then-invalid-memory-size", path,
              [(0x20000000, image[:16]),
               (0x20001000, bytes.fromhex("9147e32a68bd05fc") + bytes(8)),
               (0x20002000, bytes(16))], outcome="partial-elf-plus-raw-fallback")
    if args.case:
        assert set(args.case) <= {r["label"] for r in records}, "Unknown case label"
    failed = sum(r["validation"] == "failed" for r in records)
    report["failed"] = failed
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    print(f"{'FAIL' if failed else 'PASS'} {len(records)} stopped-CPU host-image "
          f"boundary launches; {failed} failures")
    raise SystemExit(bool(failed))


if __name__ == "__main__":
    main()
