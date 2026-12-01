import copy
import json
from pathlib import Path
import struct
import unittest

from ps5lab.smp import decode_snapshot, verify_core


class SMPEvidenceTests(unittest.TestCase):
    def test_decoder_rejects_truncation_bad_magic_and_invalid_state(self):
        with self.assertRaises(ValueError):
            decode_snapshot(bytes(16))
        with self.assertRaises(ValueError):
            decode_snapshot(bytes(0x3000))
        data = bytearray(0x3000)
        data[:8] = b"P8SMP001"
        for state, error in ((99, 0), (3, 9)):
            struct.pack_into("<II", data, 8, state, error)
            with self.subTest(state=state, error=error), self.assertRaises(ValueError):
                decode_snapshot(data)

    def test_captured_checkpoint_rejects_state_leak_missing_eoi_and_wrong_order(self):
        path = Path(__file__).parent/"fixtures/smp-core.json"
        original = json.loads(path.read_text())
        self.assertTrue(verify_core(original)["passed"])
        mutations = [
            ("shared-gs", lambda s: s["cpus"][1].update(gs_base=s["cpus"][0]["gs_base"])),
            ("kernel-context-leak", lambda s: s["cpus"][1].update(irq_kernel_gs=s["cpus"][0]["gs_base"])),
            ("missing-eoi", lambda s: s["cpus"][1].update(eoi_count=3, isr_after=0x20000)),
            ("wrong-ack-order", lambda s: s["header"].update(bsp_ack=3)),
            ("wrong-apic-id", lambda s: s["cpus"][1].update(apic_id=0)),
            ("not-a-checkpoint", lambda s: s["header"].update(state=3)),
        ]
        for label, mutate in mutations:
            sample = copy.deepcopy(original)
            mutate(sample)
            with self.subTest(label=label):
                self.assertFalse(verify_core(sample)["passed"])
