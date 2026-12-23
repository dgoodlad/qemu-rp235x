# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests of run.py's result checks, using made-up records."""
import copy
import importlib.util
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch


HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("runner", HERE / "run.py")
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)
MANIFEST = json.loads(runner.MANIFEST.read_text())


def synthetic():
    return {
        "schema": 1, "case_number": 1,
        "case_id": MANIFEST["cases"]["1"]["id"],
        "backend": "qemu", "status": "completed", "duration_seconds": 0.01,
        "qemu_exitcode": 0,
        "model_execution_profile": "accurate",
        "cores": copy.deepcopy(MANIFEST["cases"]["1"]["cores"]),
        "model_probe": {"master": 2, "kind": "test-initiator-not-channel-engine",
                        "packed": "0x11114400"},
        "provenance": {
            "execution_profile": "accurate",
            "upstream": MANIFEST["upstream"], "rom_sha256": MANIFEST["rom_sha256"],
            "manifest_sha256": runner.sha(runner.MANIFEST),
            "guest_sha256": "1" * 64, "tree_sha256": "2" * 64,
            "harness_sha256": "3" * 64, "qemu_sha256": "4" * 64,
            "sdk": MANIFEST["sdk"], "rom_source": MANIFEST["rom_source"],
            "datasheet_sha256": MANIFEST["datasheet_sha256"],
            "flash_configuration": "not accessed; physical part unidentified",
            "tools": "synthetic tool identity", "reset_recipe": "synthetic reset",
            "clock_recipe": "synthetic clock",
            "initial_state": "RAM bootstrap; salts invalid; no ROM execution",
            "scheduling": "single-threaded TCG; icount shift=0,sleep=off",
        },
    }


class Contract(unittest.TestCase):
    def test_diagnostic_memory_retains_raw_values_without_an_oracle(self):
        contract = copy.deepcopy(MANIFEST)
        contract["cases"]["1"]["diagnostic_memory"] = [
            {"address": 0x20002800, "word_count": 2}]
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "diagnostics.json"
            path.write_text(json.dumps(contract))
            record = synthetic()
            record["provenance"]["manifest_sha256"] = runner.sha(path)
            for raw in ([[0, 3]], [[0x10000, 0xffff0003]], [[0xffffffff, 0x8000]]):
                record["diagnostic_memory"] = raw
                runner.validate(record, contract, manifest_path=path)
            for invalid in (None, [], [[1]], [[True, 0]], [[0, -1]], [[0, 1 << 32]]):
                record["diagnostic_memory"] = invalid
                with self.assertRaisesRegex(ValueError, "diagnostic memory"):
                    runner.validate(record, contract, manifest_path=path)

    def test_ordered_phase_evidence_cannot_be_omitted_or_replaced(self):
        contract = copy.deepcopy(MANIFEST)
        contract["cases"]["1"]["memory_observations"] = [
            {"address": 0x20002000, "words": [1, 0x44, 0x20004000]},
            {"address": 0x20002100, "words": [2, 0x44, 0x20004101]}]
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "phases.json"
            path.write_text(json.dumps(contract))
            record = synthetic()
            record["provenance"]["manifest_sha256"] = runner.sha(path)
            record["memory_observations"] = [[1, 0x44, 0x20004000],
                                              [2, 0x44, 0x20004101]]
            runner.validate(record, contract, manifest_path=path)
            for changed in (None, [[1, 0, 0x20004000], [2, 0x44, 0x20004101]],
                            record["memory_observations"][::-1]):
                bad = copy.deepcopy(record)
                bad["memory_observations"] = changed
                with self.assertRaisesRegex(ValueError, "ordered phase"):
                    runner.validate(bad, contract, manifest_path=path)

    def test_matching_record_passes(self):
        runner.validate(synthetic(), MANIFEST)

    def test_unknown_backend_is_rejected(self):
        record = synthetic()
        record["backend"] = "hardware"
        with self.assertRaisesRegex(ValueError, "unknown backend"):
            runner.validate(record, MANIFEST)

    def test_explicit_profile_and_terminal_state_are_required(self):
        contract = copy.deepcopy(MANIFEST)
        contract["silicon_profile"] = "a4-control"
        contract["cases"]["1"]["terminal_pcs"] = [0x200004da, 0x200004dc]
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "explicit.json"
            path.write_text(json.dumps(contract))
            record = synthetic()
            record["provenance"]["manifest_sha256"] = runner.sha(path)
            record["provenance"]["silicon_profile"] = "a4-control"
            record["model_silicon_profile"] = "a4-control"
            record["model_terminal"] = {"pcs": [0x200004da, 0x200004dc],
                                        "ipsrs": [0, 0],
                                        "secure_privileged_threads": 2}
            runner.validate(record, contract, manifest_path=path)
            for key, value in (("model_silicon_profile", "a2"),
                               ("model_silicon_profile", None),
                               ("model_terminal", {"pcs": [0x200004da, 0x200000a2],
                                                   "ipsrs": [0, 0],
                                                   "secure_privileged_threads": 2}),
                               ("model_terminal", {"pcs": [0x200004da] * 2,
                                                   "ipsrs": [0, 5],
                                                   "secure_privileged_threads": 1})):
                bad = copy.deepcopy(record)
                bad[key] = value
                with self.assertRaises(ValueError):
                    runner.validate(bad, contract, manifest_path=path)

    def test_result_is_bound_to_its_manifest(self):
        with tempfile.TemporaryDirectory() as temp:
            manifest = Path(temp) / "offline.json"
            result = Path(temp) / "result.json"
            manifest.write_text(json.dumps(MANIFEST))
            record = synthetic()
            record["provenance"]["manifest_sha256"] = runner.sha(manifest)
            command = [sys.executable, str(HERE / "run.py"), "check-result",
                       str(result), "--manifest", str(manifest)]
            result.write_text(json.dumps(record))
            accepted = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(accepted.returncode, 0, accepted.stderr)
            record["provenance"]["manifest_sha256"] = runner.sha(runner.MANIFEST)
            result.write_text(json.dumps(record))
            rejected = subprocess.run(command, capture_output=True, text=True)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("manifest identity", rejected.stderr)

    def test_socket_waits_for_listen_but_not_past_exit_or_deadline(self):
        process = Mock()
        process.poll.return_value = None
        with tempfile.TemporaryDirectory() as temp, socket.socket(socket.AF_UNIX) as server:
            path = Path(temp) / "qmp"
            server.bind(str(path))
            # Keep the listener unavailable until the first real connect is refused.
            with patch.object(runner.time, "sleep", side_effect=lambda _: server.listen()):
                with runner.qemu_socket(path, process, time.monotonic() + 1) as client:
                    self.assertEqual(client.getpeername(), str(path))
            with self.assertRaisesRegex(ValueError, "deadline expired"):
                with runner.qemu_socket(path, process, time.monotonic()):
                    self.fail("connected after the deadline")
            process.poll.return_value = 1
            with self.assertRaisesRegex(ValueError, "QEMU exited"):
                with runner.qemu_socket(path, process, time.monotonic() + 1):
                    self.fail("connected after QEMU exited")

    def test_completion_does_not_hide_failed_backend_exit(self):
        for code in (1, -6, -11, None, False):
            with self.subTest(exitcode=code):
                record = synthetic()
                record["qemu_exitcode"] = code
                with self.assertRaisesRegex(ValueError, "QEMU exit"):
                    runner.validate(record, MANIFEST)
        record = synthetic()
        record["qemu_exitcode"] = -15
        runner.validate(record, MANIFEST)

    def test_initial_state_and_flash_must_match_the_case(self):
        for number in (16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 28, 29, 30, 31, 32, 33, 34, 51, 54, 60, 61, 62):
            with self.subTest(case=number):
                record = synthetic()
                record["case_number"] = number
                record["case_id"] = MANIFEST["cases"][str(number)]["id"]
                record["cores"] = copy.deepcopy(
                    MANIFEST["cases"][str(number)]["cores"])
                if number in (19, 28, 29, 60):
                    with self.assertRaisesRegex(ValueError, "initial state"):
                        runner.validate(record, MANIFEST)
                    record["provenance"]["initial_state"] = (
                        MANIFEST["cases"][str(number)]["initial_state"])
                if number in (30, 31, 34):
                    case = MANIFEST["cases"][str(number)]
                    with self.assertRaisesRegex(ValueError, "flash provenance"):
                        runner.validate(record, MANIFEST)
                    record["provenance"]["flash_configuration"] = case["flash_configuration"]
                    record["provenance"]["flash_sha256"] = "0" * 64
                    with self.assertRaisesRegex(ValueError, "flash image pin"):
                        runner.validate(record, MANIFEST)
                    record["provenance"]["flash_sha256"] = case["flash_sha256"]
                runner.validate(record, MANIFEST)

    def test_observation_corruptions(self):
        # Core identity, completion, guards, payload, fault count/type/status/address.
        for core in (0, 1):
            for word in (0, 1, 3, 4, 12, 13, 14, 15, 16, 17):
                with self.subTest(core=core, word=word):
                    record = synthetic()
                    record["cores"][core][word] ^= 1
                    with self.assertRaises(ValueError):
                        runner.validate(record, MANIFEST)
        record = synthetic()
        record["cores"].reverse()
        with self.assertRaises(ValueError):
            runner.validate(record, MANIFEST)

    def test_master_identity_and_invented_channels(self):
        for change in ({"master": 0}, {"channel": 15}, {"packed": "0x11110000"}):
            record = synthetic()
            record["model_probe"].update(change)
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)

    def test_missing_provenance(self):
        for key in ("upstream", "rom_sha256", "manifest_sha256", "guest_sha256",
                    "tree_sha256", "harness_sha256", "tools", "reset_recipe",
                    "initial_state", "clock_recipe", "sdk", "rom_source",
                    "datasheet_sha256", "flash_configuration", "qemu_sha256", "scheduling"):
            with self.subTest(field=key):
                record = synthetic()
                del record["provenance"][key]
                with self.assertRaises((KeyError, ValueError)):
                    runner.validate(record, MANIFEST)

    def test_execution_categories_and_deadline(self):
        record = synthetic()
        record["error"] = "late observation failure after mailbox completion"
        with self.assertRaises(ValueError):
            runner.validate(record, MANIFEST)
        for status in ("blocked", "unsupported", "execution-uncertain", "timeout", "failed"):
            record = synthetic()
            record["status"] = status
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)
        for duration in (0, -1, 11, float("nan")):
            record = synthetic()
            record["duration_seconds"] = duration
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)

    def test_stalled_instruction_observations(self):
        for number in (9, 10):
            record = synthetic()
            record["case_number"] = number
            record["case_id"] = MANIFEST["cases"][str(number)]["id"]
            record["cores"] = copy.deepcopy(MANIFEST["cases"][str(number)]["cores"])
            guest = runner.ROOT / f"build/rp2350/case{number}.elf"
            record["provenance"]["guest_sha256"] = runner.sha(guest)
            expected = runner.stall_pcs(guest, number)
            record["model_stall_probe"] = {
                "expected_pcs": expected, "pcs": [expected[:], expected[:]]}
            runner.validate(record, MANIFEST)
            record["model_stall_probe"]["pcs"][1][1] += 4
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)
            for wrong in ([0, 0], [None, None], [True, True]):
                record["model_stall_probe"] = {
                    "expected_pcs": wrong, "pcs": [wrong[:], wrong[:]]}
                with self.assertRaises(ValueError):
                    runner.validate(record, MANIFEST)
            record["provenance"]["guest_sha256"] = "0" * 64
            record["model_stall_probe"] = {
                "expected_pcs": expected, "pcs": [expected[:], expected[:]]}
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)

    def test_wrong_pins(self):
        for key in ("upstream", "rom_sha256", "manifest_sha256"):
            record = synthetic()
            record["provenance"][key] = "0" * 64
            with self.assertRaises(ValueError):
                runner.validate(record, MANIFEST)


if __name__ == "__main__":
    unittest.main()
