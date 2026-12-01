import json
from pathlib import Path
import struct
import tempfile
import unittest

from ps5lab.boot_comparison import compare_manifest, scan_text, historical_entry, validate_output_path
from ps5lab.harness import sha256
from ps5lab.msr_probe import decode_mailbox, validate_mailbox


class BootComparisonTests(unittest.TestCase):
    def test_reference_failures_never_become_thread_scheduler_or_filesystem_success(self):
        text = ("SIE CONFIDENTIAL\nCPU: AMD EPYC\nDevice configuration finished.\n"
                "module_register_init: MOD_LOAD (tmpfs, 0, 0) error 17\n"
                "_taskqueue_start_threads: kthread_add(test): error 12\n"
                "cdinit_proc kproc_create fail.\n"
                "sx_slock(allproc): SceSwapper has nonsleeping lock\n")
        result = scan_text(text)
        self.assertEqual(result["printed_observations"]["thread_creation"], [])
        self.assertEqual(result["printed_observations"]["scheduler_progress"], [])
        self.assertEqual(result["printed_observations"]["filesystem_initialization"], [])
        self.assertEqual(len([r for r in result["failures"] if r["stage"] == "thread_creation"]), 2)
        self.assertEqual(result["fatal_observations"][-1]["kind"], "terminal-lock-frontier")

    def manifest(self, folder, labels=("reference",)):
        log = folder / "serial.log"
        log.write_text("SIE CONFIDENTIAL\nDevice configuration finished.\nOpenRC 0.63.2 is starting\n")
        spec = {"format": "ps5lab-boot-comparison-v1", "inputs": [
            {"id": label, "kind": "reference-log", "directory": ".", "console": "serial.log",
             "files_sha256": {"serial.log": sha256(log)}} for label in labels]}
        path = folder / "manifest.json"
        path.write_text(json.dumps(spec))
        return path

    def test_identical_prints_cannot_establish_execution_or_equivalence(self):
        with tempfile.TemporaryDirectory() as temp:
            result = compare_manifest(self.manifest(Path(temp), ("reference", "other-recording")))
            self.assertFalse(result["execution_performed"])
            self.assertFalse(result["environments_equivalent"])
            self.assertEqual(result["pairwise_comparisons"][0]["shared_printed_categories"],
                             ["kernel_entry", "device_configuration", "userspace_startup"])
            self.assertFalse(result["pairwise_comparisons"][0]["equivalence_established"])
            for trace in result["traces"]:
                self.assertIsNone(trace["last_verified_execution_milestone"])
                self.assertEqual(trace["verified_milestones"], {})
                self.assertTrue(trace["printed_observations"]["userspace_startup"])

    def test_modified_log_is_rejected_before_comparison(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            manifest = self.manifest(folder)
            (folder / "serial.log").write_text("forged later progress")
            with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                compare_manifest(manifest)
            before = (folder / "serial.log").read_bytes()
            for target in (manifest, folder / "serial.log"):
                with self.assertRaisesRegex(ValueError, "overwrite an input"):
                    validate_output_path(manifest, target)
            self.assertEqual((folder / "serial.log").read_bytes(), before)

    def test_corroboration_cannot_escape_pinned_directory(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            manifest = self.manifest(folder)
            child = folder / "child"
            child.mkdir()
            config = json.loads(manifest.read_text())
            config["inputs"][0].update(directory="child", console="../serial.log",
                files_sha256={"../serial.log": sha256(folder / "serial.log")})
            manifest.write_text(json.dumps(config))
            with self.assertRaisesRegex(ValueError, "escapes"):
                compare_manifest(manifest)

    def test_historical_entry_requires_side_effect_and_contiguous_steps(self):
        observation = {"verified": True, "source_sha256": "a"*64, "bda_before": "0000", "bda_after": "3412",
                       "steps": [{"before": {"rip": i}, "after": {"rip": i+1}, "source_bytes_match": True} for i in range(9)]}
        self.assertTrue(historical_entry(observation))
        observation["steps"][3]["before"]["rip"] = 100
        self.assertFalse(historical_entry(observation))
        observation["bda_after"] = "0000"
        self.assertFalse(historical_entry(observation))


class MSRMailboxTests(unittest.TestCase):
    def test_corrupt_or_unbounded_mailbox_cannot_pass(self):
        data = bytearray(0x408)
        data[:8] = b"P7MSR001"
        struct.pack_into("<6I", data, 8, 1, 18, 6, 0xc0000102, 48, 0)
        self.assertFalse(validate_mailbox(decode_mailbox(data)))
        struct.pack_into("<I", data, 28, 19)
        with self.assertRaises(ValueError):
            decode_mailbox(data)
        with self.assertRaises(ValueError):
            decode_mailbox(data[:32])
