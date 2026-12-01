import struct
import unittest
from ps5lab.boot_envelope import parse_envelope,MAGIC


def envelope():
    data=bytearray(0x430);data[:4]=MAGIC
    struct.pack_into('<3I',data,4,0x400,0xb0,0x30)
    return data


class BootEnvelopeTests(unittest.TestCase):
    def test_exact_extent_and_no_authentication_claim(self):
        r=parse_envelope(envelope(),exact=True)
        self.assertEqual(r['end'],0x430);self.assertFalse(r['boot_handoff_verified'])
        self.assertFalse(r['signature_authenticated']);self.assertIsNone(r['executable_architecture'])

    def test_embedded_extent_does_not_consume_nand_tail(self):
        r=parse_envelope(bytes(0x800)+envelope()+bytes(100),0x800)
        self.assertEqual(r['end'],0xc30)
        with self.assertRaises(ValueError):parse_envelope(envelope()+bytes(1),exact=True)

    def test_truncated_header_and_payload(self):
        for raw in (envelope()[:16],envelope()[:-1]):
            with self.subTest(size=len(raw)),self.assertRaises(ValueError):parse_envelope(raw)

    def test_extent_and_layout_words_not_guessed(self):
        for offset,value in ((4,0x200),(8,0x80),(12,0),(12,0xffffffff)):
            raw=envelope();struct.pack_into('<I',raw,offset,value)
            with self.subTest(offset=offset,value=value),self.assertRaises(ValueError):parse_envelope(raw)

    def test_false_magic_and_invalid_offset(self):
        raw=envelope();raw[0]=0
        with self.assertRaises(ValueError):parse_envelope(raw)
        for offset in (-1,True,0x1000):
            with self.subTest(offset=offset),self.assertRaises(ValueError):parse_envelope(envelope(),offset)
