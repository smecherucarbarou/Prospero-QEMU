# SPDX-License-Identifier: MIT
"""Captured-ROM input integrity only; fixtures are independently authored."""
import hashlib
import struct
import tempfile
import unittest
from pathlib import Path

from prospero.boot.handoff import HandoffError, gpu_rom_input
from prospero.run import gpu_rom_arguments


class CapturedGpuRomInput(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        raw = bytearray(512)
        raw[:3] = b'\x55\xaa\x01'
        struct.pack_into('<H',raw,0x18,0x80)
        struct.pack_into('<H',raw,0x48,0xb0)
        raw[0x80:0x84] = b'PCIR'
        struct.pack_into('<HH',raw,0x84,0x1002,0x13dc)
        raw[0xb4:0xb8] = b'ATOM'
        self.raw = bytes(raw)
        self.path = self.root/'capture.bin'
        self.path.write_bytes(raw)
        self.profile = {'legacy_gpu_rom':{'path':'capture.bin',
            'sha256':hashlib.sha256(raw).hexdigest(),'source':'authored test fixture'}}

    def test_default_profile_has_no_rom_input(self):
        self.assertIsNone(gpu_rom_input({},self.root/'profile.json'))

    def test_relative_capture_is_byte_preserved_and_checksum_is_not_repaired(self):
        raw, facts = gpu_rom_input(self.profile,self.root/'profile.json')
        self.assertEqual(raw,self.raw)
        self.assertEqual(facts['checksum_mod256'],sum(self.raw)&255)
        self.assertNotEqual(facts['checksum_mod256'],0)
        self.assertEqual(facts['device'],0x13dc)
        self.assertEqual(self.path.read_bytes(),self.raw)

    def test_same_profile_cannot_silently_change_rom_bytes(self):
        changed = bytearray(self.raw)
        changed[-1] ^= 1
        self.path.write_bytes(changed)
        with self.assertRaisesRegex(HandoffError,'digest mismatch'):
            gpu_rom_input(self.profile,self.root/'profile.json')

    def test_launcher_pairs_captured_rom_with_gpu_id(self):
        _, rom = gpu_rom_input(self.profile, self.root / 'profile.json')
        manifest = {'legacy_gpu_rom': rom}
        override = ['-global', 'prospero-gpu.device-id=0x13dc']
        self.assertEqual(gpu_rom_arguments(manifest, []), override)
        self.assertEqual(gpu_rom_arguments(manifest, override), [])
        self.assertEqual(gpu_rom_arguments({}, []), [])
        with self.assertRaisesRegex(ValueError, 'match captured ATOM ROM'):
            gpu_rom_arguments(manifest, override + ['-global', 'prospero-gpu.device-id=0x13fc'])

    def test_rejects_out_of_range_header_and_unrelated_device(self):
        for offset, value, message in [(0x48,0x1ff,'bounded PCIR/ATOM'),
                                       (0x86,0x9999,'Prospero GPU')]:
            raw = bytearray(self.raw)
            struct.pack_into('<H',raw,offset,value)
            self.path.write_bytes(raw)
            self.profile['legacy_gpu_rom']['sha256'] = hashlib.sha256(raw).hexdigest()
            with self.assertRaisesRegex(HandoffError,message):
                gpu_rom_input(self.profile,self.root/'profile.json')


if __name__ == '__main__':
    unittest.main()
