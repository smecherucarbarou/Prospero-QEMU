import hashlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile
import zlib

from ps5lab.firmware import FirmwareFormatError
from ps5lab.firmware_components import (SafeOutput,analyze_pup_components,block_plan,
    inflate_chunks,inspect_component,parse_accessible_pup,parse_elf,parse_self,safe_relative)


def elf(payload=b'Independent fixture code'):
    data=bytearray(256+len(payload));data[:16]=b'\x7fELF\x02\x01\x01'+bytes(9)
    struct.pack_into('<HHIQQQIHHHHHH',data,16,2,62,1,0x400000,64,0,0,64,56,1,0,0,0)
    struct.pack_into('<II6Q',data,64,1,5,256,0x400000,0,len(payload),len(payload),256)
    data[256:]=payload;return bytes(data)


def pup(entries):
    header=32+32*len(entries);data=bytearray(header)
    for i,(flags,flags2,stored,plain) in enumerate(entries):
        struct.pack_into('<IIQQQ',data,32+i*32,flags,flags2,len(data),len(stored),plain)
        data.extend(stored)
    struct.pack_into('<IIHBBHHQHHI',data,0,0xeef51454,0x32010110,4,0,0,header,0,len(data),len(entries),0,0)
    return bytes(data)


def blocked(mask=15,raw_first=False):
    parts=[b'A'*4096,b'B'*123];stored=bytearray();extents=bytearray()
    for i,data in enumerate(parts):
        if raw_first and i==0:encoded=len(data);chunk=data
        else:
            payload=zlib.compress(data);span=(len(payload)+mask)&~mask;pad=span-len(payload)
            encoded=span|pad;chunk=payload+bytes(pad)
        extents.extend(struct.pack('<II',len(stored),encoded));stored.extend(chunk)
    table=bytes(64)+extents
    image=pup([(1<<20|7,0,table,len(table)),(5<<20|0x80e,1 if mask==511 else 0,bytes(stored),sum(map(len,parts)))])
    return image,b''.join(parts)


class FirmwareComponentTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.root=Path(self.temp.name)

    def tearDown(self):self.temp.cleanup()

    def analyze(self,data):
        source=self.root/'input.dec'
        if not source.exists() or source.read_bytes()!=data:source.write_bytes(data)
        return analyze_pup_components(source,self.root/'output',hashlib.sha256(data).hexdigest(),len(data))

    def test_readable_header_extraction_hashes_and_plain_elf_are_separate_from_boot_ready(self):
        image=pup([(5<<20|6,0,elf(),len(elf()))]);report=self.analyze(image)
        self.assertTrue(report['plaintext_kernel_found']);self.assertFalse(report['boot_experiment_justified'])
        self.assertEqual(report['components'][0]['sha256'],hashlib.sha256(elf()).hexdigest())
        self.assertEqual(report['components'][0]['analysis']['entry'],0x400000)
        self.assertEqual((self.root/'input.dec').read_bytes(),image)

    def test_encrypted_or_truncated_extended_header_not_used_for_extraction(self):
        for data in (bytes.fromhex('5414f5ee1001013204000000d005400e')+b'X'*64,b'garbage'):
            with self.subTest(length=len(data)),self.assertRaises(FirmwareFormatError):
                parse_accessible_pup(io.BytesIO(data),len(data))

    def test_segment_out_of_bounds_and_expansion_bomb_rejected_before_output(self):
        for field,value in ((40,1<<40),(56,5<<30)):
            data=bytearray(pup([(5<<20|6,0,b'X',1)]));struct.pack_into('<Q',data,field,value)
            with self.subTest(field=field),self.assertRaises(FirmwareFormatError):self.analyze(data)
        self.assertFalse((self.root/'output').exists())

    def test_blocked_zlib_with_16_and_512_byte_extent_granularity(self):
        for mask in (15,511):
            image,expected=blocked(mask)
            source=self.root/f'input-{mask}';source.write_bytes(image)
            r=analyze_pup_components(source,self.root/f'out-{mask}')
            self.assertEqual(r['errors'],[])
            decoded=next(x for x in r['components'] if x['transform'].startswith('Validated'))
            self.assertEqual((self.root/f'out-{mask}'/decoded['path']).read_bytes(),expected)
            self.assertTrue(all(b['zlib_checksum_valid'] for b in decoded['compression_blocks']))

    def test_mixed_raw_and_compressed_blocks(self):
        image,expected=blocked(raw_first=True);r=self.analyze(image)
        decoded=next(x for x in r['components'] if x['transform'].startswith('Validated'))
        self.assertEqual((self.root/'output'/decoded['path']).read_bytes(),expected)

    def test_block_table_corruption_rejected_before_writing(self):
        image,_=blocked();data=bytearray(image)
        # First extent's relative offset is after 64 digest bytes.
        table_offset=96;struct.pack_into('<I',data,table_offset+64,0x100000)
        with self.assertRaisesRegex(FirmwareFormatError,'extent'):self.analyze(data)
        self.assertFalse((self.root/'output').exists())

    def test_bad_zlib_checksum_no_accepted_output_and_exact_length_enforced(self):
        payload=zlib.compress(b'A'*100);bad=payload[:-1]+bytes([payload[-1]^1])
        writer=SafeOutput(self.root/'out')
        with self.assertRaisesRegex(FirmwareFormatError,'checksum'):
            writer.write('bad',inflate_chunks(io.BytesIO(bad),len(bad),0,len(bad),100,{}),100)
        self.assertFalse((self.root/'out/bad').exists())
        with self.assertRaisesRegex(FirmwareFormatError,'exceeds'):
            list(inflate_chunks(io.BytesIO(payload),len(payload),0,len(payload),99,{}))

    def test_self_elf_metadata_does_not_become_a_plaintext_executable(self):
        data=bytearray(0x130)
        struct.pack_into('<IBBBBIHHQHHI',data,0,0xeef51454,16,1,1,50,0x10000701,0x100,16,len(data),1,0,0)
        struct.pack_into('<4Q',data,32,2,0x110,32,32)
        embedded=elf(b'X'*32);data[64:64+120]=embedded[:120]
        info=parse_self(io.BytesIO(data),len(data))
        self.assertEqual(info['embedded_elf']['entry'],0x400000)
        self.assertTrue(info['embedded_elf']['program_headers_only'])
        path=self.root/'wrapper.self';path.write_bytes(data)
        result=inspect_component(path)
        self.assertEqual(result['format'],'Sony SELF');self.assertFalse(result['plaintext_executable'])
        with_trailer=data+bytes(32)
        self.assertEqual(parse_self(io.BytesIO(with_trailer),len(with_trailer))['trailing_bytes_outside_declared_self'],32)
        # ARM32 EAP metadata is not an amd64 host-kernel entry contract.
        arm=bytearray(data);arm[64:64+16]=b'\x7fELF\x01\x01\x01'+bytes(9)
        struct.pack_into('<HHIIIIIHHHHHH',arm,80,3,40,1,0xc0001000,52,0,0,52,32,1,0,0,0)
        struct.pack_into('<8I',arm,64+52,1,256,0xc0001000,0,32,32,5,256)
        info=parse_self(io.BytesIO(arm),len(arm))
        self.assertEqual(info['embedded_elf']['architecture'],'ARM')
        self.assertEqual(info['embedded_elf']['class_bits'],32)
        self.assertFalse(info['standalone_plaintext_elf'])

    def test_standalone_elf_missing_load_bytes_is_rejected(self):
        data=elf()[:260]
        with self.assertRaisesRegex(FirmwareFormatError,'not present'):parse_elf(io.BytesIO(data),len(data))

    def test_cached_output_is_recomputed_and_never_overwritten(self):
        image=pup([(5<<20|6,0,b'opaque',6)]);a=self.analyze(image);b=self.analyze(image)
        self.assertEqual(a,b)
        path=self.root/'output'/a['components'][0]['path'];path.write_bytes(b'CHANGED')
        with self.assertRaisesRegex(FirmwareFormatError,'never overwrite'):self.analyze(image)
        self.assertEqual(path.read_bytes(),b'CHANGED')

    def test_traversal_windows_names_and_output_budget_rejected(self):
        for name in ('../outside','/absolute','C:drive','a\\b','a/../b','NUL','CON.txt','a.','a//b','a|b'):
            with self.subTest(name=name),self.assertRaises(FirmwareFormatError):safe_relative(name)
        writer=SafeOutput(self.root/'out',3)
        with self.assertRaisesRegex(FirmwareFormatError,'budget'):writer.write('large',[b'abcd'],4)

    def test_zip_traversal_is_rejected_before_any_nested_file_is_written(self):
        zipped=io.BytesIO()
        with zipfile.ZipFile(zipped,'w') as z:z.writestr('../outside',b'NO')
        payload=zipped.getvalue();r=self.analyze(pup([(0x16<<20|6,0,payload,len(payload))]))
        self.assertEqual(len(r['errors']),1);self.assertIn('Unsafe',r['errors'][0]['error'])
        self.assertFalse((self.root/'outside').exists());self.assertEqual(r['extracted_files'],1)
        # The observed public-suffix ZIP has 1466 small entries. A safe archive
        # above the former 1024-entry limit must still extract deterministically.
        good=io.BytesIO()
        with zipfile.ZipFile(good,'w') as z:
            for i in range(1025):z.writestr(f'suffix-{i}',b'fixture')
        payload=good.getvalue();source=self.root/'large-zip-input';source.write_bytes(pup([(0x16<<20|6,0,payload,len(payload))]))
        result=analyze_pup_components(source,self.root/'large-zip-output')
        self.assertEqual(result['errors'],[]);self.assertEqual(result['extracted_files'],1026)

    def test_wrong_primary_hash_prevents_extraction(self):
        source=self.root/'input';source.write_bytes(pup([(6,0,b'x',1)]))
        with self.assertRaisesRegex(FirmwareFormatError,'SHA-256'):
            analyze_pup_components(source,self.root/'out','0'*64)
        self.assertFalse((self.root/'out').exists())

    def test_only_bounded_compressed_tail_overlap_is_recorded(self):
        data=bytearray(pup([(0xf<<20|8,0,b'ABCD',10),(4<<20|6,0,b'XYZ',3)]))
        struct.pack_into('<Q',data,48,7)
        info=parse_accessible_pup(io.BytesIO(data),len(data))
        self.assertEqual(info['declared_overlaps'][0]['bytes'],3)
        struct.pack_into('<I',data,32,0xf<<20)
        with self.assertRaisesRegex(FirmwareFormatError,'overlapping'):parse_accessible_pup(io.BytesIO(data),len(data))
