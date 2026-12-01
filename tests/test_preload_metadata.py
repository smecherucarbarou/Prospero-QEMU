import struct
import unittest
from ps5lab.preload_metadata import parse_preload,parse_efi_map


def record(tag,payload):
    return struct.pack('<II',tag,len(payload))+payload+bytes((-len(payload))%8)


class PreloadTests(unittest.TestCase):
    def test_u32_headers_eight_byte_alignment_and_bounded_terminator(self):
        raw=record(1,b'kernel\0')+record(2,b'elf kernel\0')+bytes(8)
        rows,size=parse_preload(raw,0,len(raw))
        self.assertEqual(size,len(raw));self.assertEqual(rows[1]['offset'],16)
        self.assertEqual(rows[1]['payload'],b'elf kernel\0')
        with self.assertRaises(ValueError):parse_preload(raw,0,len(raw)-1)

    def test_overflow_length_missing_end_and_invalid_end_rejected(self):
        for raw in (struct.pack('<II',1,0xffffffff),struct.pack('<II',0,1),record(1,b'kernel\0')):
            with self.assertRaises(ValueError):parse_preload(raw,0,len(raw))

    def test_efi_header_32_and_variable_descriptor_stride(self):
        descriptor=struct.pack('<II4Q',7,0,0x100000,0,16,15)+bytes(8)
        raw=struct.pack('<QQI',48,48,1)+bytes(12)+descriptor
        result=parse_efi_map(raw)
        self.assertEqual(result['descriptor_size'],48)
        self.assertEqual(result['entries'][0]['end'],0x110000)
        for bad in (raw[:-1],struct.pack('<QQI',48,0,1)+raw[20:]):
            with self.assertRaises(ValueError):parse_efi_map(bad)

    def test_efi_overlapping_or_wrapping_extents_are_not_a_valid_map(self):
        d=struct.pack('<II4Q',7,0,0x1000,0,2,15)
        raw=struct.pack('<QQI',80,40,1)+bytes(12)+d+d
        with self.assertRaises(ValueError):parse_efi_map(raw)
        d=struct.pack('<II4Q',7,0,0xfffffffffffff000,0,2,15)
        raw=struct.pack('<QQI',40,40,1)+bytes(12)+d
        with self.assertRaises(ValueError):parse_efi_map(raw)


if __name__=='__main__':unittest.main()
