import unittest
from ps5lab.audit import parse_patches


class PatchAuditTests(unittest.TestCase):
    def test_truncated_patch_table_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "Parsed"):
            parse_patches("PATCH_COUNT equ 1\npatch_table:\n")

    def test_old_byte_length_mismatch_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "size mismatch"):
            parse_patches("PATCH_COUNT equ 1\n dd 0x1 ; example\n dd 2\n db 1\n db 2,3\n")

    def test_patch_byte_values_and_annotation_preserved(self):
        record = parse_patches("PATCH_COUNT equ 1\n dd 0x10 ; putc->debugcon\n dd 2\n db 1,2\n db 3,4\n")[0]
        self.assertEqual(record["offset"], 16)
        self.assertEqual(record["old_hex"], "0102")
        self.assertEqual(record["new_hex"], "0304")
        self.assertEqual(record["classification_hint"], "missing-hardware-or-hypervisor")
