# SPDX-License-Identifier: MIT
"""Authored fixtures for the read-only native GPU evidence decoder."""
import unittest
from prospero.gpu_translation import lookup_gbase, lookup_pci_model


class NativeGpuTranslationEvidence(unittest.TestCase):
    def setUp(self):
        self.words = {0x1000: 0x2005, 0x2000: 0x3005}

    def read(self, address, size):
        self.assertEqual(size, 8)
        return self.words[address].to_bytes(8, 'little')

    def test_native_64k_tf_subentry_differs_from_x86_4k_index(self):
        self.words.update({0x3000: (4 << 59) | 0x4005,
                           0x4000: (1 << 56) | (1 << 59) | 0x4885,
                           0x48a0: 0x3000008800173})
        result = lookup_gbase(self.read, 0x1000, 0x8123)
        self.assertIsNone(result.error)
        self.assertEqual(result.physical, 0x8800123)
        self.assertEqual(result.page_size, 8192)
        self.assertEqual(result.steps[-1]['address'], '0x48a0')
        self.assertTrue(result.system)

    def test_8k_64k_and_large_native_leaves(self):
        for bfs, size, offset in [(1, 8192, 0x1234), (4, 65536, 0x9234)]:
            self.words.update({0x3000: (bfs << 59) | 0x4005, 0x4000: 0x8800073})
            result = lookup_gbase(self.read, 0x1000, offset)
            self.assertIsNone(result.error)
            self.assertEqual(result.physical, 0x8800000 + offset)
            self.assertEqual(result.page_size, size)
        self.words[0x3000] = (1 << 54) | 0x8800073
        result = lookup_gbase(self.read, 0x1000, 0x14234)
        self.assertEqual(result.page_size, 0x200000)
        self.assertEqual(result.physical, 0x8814234)

    def test_invalid_missing_protected_and_unreadable_entries_never_resolve(self):
        for leaf in [0, 0x10, 0x8800053, 0x880007b, (1 << 51) | 0x8800073]:
            self.words.update({0x3000: (1 << 59) | 0x4005, 0x4000: leaf})
            result = lookup_gbase(self.read, 0x1000, 0)
            self.assertIsNotNone(result.error)
            self.assertIsNone(result.physical)
        del self.words[0x4000]
        self.assertIn('16384', lookup_gbase(self.read, 0x1000, 0).error)
        self.words[0x3000] = (3 << 59) | 0x4005
        self.assertIn('unsupported', lookup_gbase(self.read, 0x1000, 0).error)

    def test_read_permission_does_not_imply_write_permission(self):
        self.words.update({0x3000: (1 << 59) | 0x4005, 0x4000: 0x8800033})
        self.assertIsNone(lookup_gbase(self.read, 0x1000, 0).error)
        self.assertIsNotNone(lookup_gbase(self.read, 0x1000, 0, write=True).error)

    def test_gpu_mapping_never_satisfies_absent_pci_mapping(self):
        self.words.update({0x3000: (1 << 59) | 0x4005, 0x4000: 0x8800073,
                           0x5000: 0xf0000000006067, 0x6000: 0})
        self.assertIsNone(lookup_gbase(self.read, 0x1000, 0).error)
        pci = lookup_pci_model(self.read, 0x5000, 0)
        self.assertEqual(pci['error'], 'PCI model read fault')
        self.assertIsNone(pci['physical'])
        self.assertEqual(pci['steps'][-1]['level'], 1)


if __name__ == '__main__':
    unittest.main()
