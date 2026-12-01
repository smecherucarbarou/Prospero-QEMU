import hashlib
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from ps5lab.binary_profile import profile_binary,compression_probe
from ps5lab.harness import ROOT


def elf():
    data=bytearray(272);data[:16]=b'\x7fELF\x02\x01\x01'+bytes(9)
    struct.pack_into('<HHIQQQIHHHHHH',data,16,2,62,1,0x1000,64,0,0,64,56,1,0,0,0)
    struct.pack_into('<II6Q',data,64,1,5,256,0x1000,0,16,16,256)
    data[256:]=b'\x90'*15+b'\xc3';return bytes(data)


class BinaryProfileTests(unittest.TestCase):
    def setUp(self):self.temp=tempfile.TemporaryDirectory();self.root=Path(self.temp.name)
    def tearDown(self):self.temp.cleanup()
    def file(self,data):
        path=self.root/'artifact';path.write_bytes(data);return path

    def test_uniform_entropy_is_not_an_encryption_or_code_verdict(self):
        data=bytes(range(256))*32;path=self.file(data)
        a=profile_binary(path,4096,0);b=profile_binary(path,4096,0)
        self.assertEqual(a,b);self.assertEqual(a['global_entropy_bits_per_byte'],8)
        self.assertFalse(a['encryption_identified']);self.assertFalse(a['instruction_stream_identified'])
        self.assertEqual(a['header_hex'],data[:128].hex());self.assertEqual(a['footer_hex'],data[-128:].hex())
        self.assertEqual(path.read_bytes(),data);self.assertEqual(len(a['duplicate_4k_groups']),1)
        other=self.root/'other.json';other.write_bytes(b'Existing input, not a report')
        for output in (path,other):
            run=subprocess.run([sys.executable,str(ROOT/'scripts/inspect-boot-artifact.py'),str(path),'--output',str(output)],
                capture_output=True,timeout=5)
            self.assertEqual(run.returncode,2)
        self.assertEqual(path.read_bytes(),data);self.assertEqual(other.read_bytes(),b'Existing input, not a report')

    def test_compression_needs_eof_checksum_and_exact_readonly_output_hash(self):
        plain=b'Independent compressed fixture '*100;encoded=zlib.compress(plain);path=self.file(b'xx'+encoded)
        good=compression_probe(path,2,'zlib')
        self.assertEqual(good['status'],'VERIFIED_FRAMED_STREAM')
        self.assertEqual(good['output_sha256'],hashlib.sha256(plain).hexdigest())
        self.assertFalse(good['plaintext_output_written'])
        damaged=encoded[:-1]+bytes([encoded[-1]^1]);path=self.file(damaged)
        self.assertEqual(compression_probe(path,0,'zlib')['status'],'INVALID_FRAME_OR_CHECKSUM')

    def test_limits_and_preset_dictionary_remain_unresolved(self):
        path=self.file(zlib.compress(b'X'*1000))
        self.assertEqual(compression_probe(path,0,'zlib',output_limit=50)['status'],'OUTPUT_LIMIT_UNRESOLVED')
        self.assertIn('UNRESOLVED',compression_probe(path,0,'zlib',input_limit=5)['status'])
        encoder=zlib.compressobj(zdict=b'fixture dictionary');encoded=encoder.compress(b'fixture dictionary')+encoder.flush()
        self.assertEqual(compression_probe(self.file(encoded),0,'zlib')['status'],'PRESET_DICTIONARY_REQUIRED_UNRESOLVED')

    def test_standalone_elf_layout_and_missing_payload_are_distinguished(self):
        good=profile_binary(self.file(elf()),4096,0)
        self.assertTrue(good['standalone_elf_layout_verified']);self.assertFalse(good['boot_contract_verified'])
        self.assertFalse(good['instruction_stream_identified'])
        truncated=profile_binary(self.file(elf()[:130]),4096,0)
        self.assertFalse(truncated['standalone_elf_layout_verified'])
        self.assertFalse(truncated['elf_metadata_candidates'][0]['metadata_valid'])

    def test_self_embedded_elf_header_never_certifies_standalone_plaintext(self):
        data=bytearray(768)
        struct.pack_into('<IBBBBIHHQHHI',data,0,0xeef51454,16,1,1,50,0x10000701,256,16,len(data),1,0,0)
        struct.pack_into('<4Q',data,32,2,512,32,32)
        data[64:184]=elf()[:120]
        report=profile_binary(self.file(data),4096,0)
        self.assertEqual(report['header_format'],'Sony SELF')
        self.assertFalse(report['standalone_elf_layout_verified'])
        self.assertTrue(report['elf_metadata_candidates'][0]['metadata_valid'])
        self.assertFalse(report['elf_metadata_candidates'][0]['independently_bound_file'])

    def test_signatures_and_keywords_across_window_boundaries_count_once(self):
        data=bytes(4094)+b'\x7fELF'+bytes(4096-5)+b'releases/10.60'+bytes(10)
        report=profile_binary(self.file(data),4096,0)
        self.assertEqual(report['signature_hits']['ELF']['first_offsets'],[4094])
        self.assertEqual(report['signature_hits']['ELF']['count'],1)
        self.assertEqual(report['metadata_keyword_hits']['releases/']['count'],1)
        self.assertEqual(report['metadata_keyword_hits']['10.60']['count'],1)
