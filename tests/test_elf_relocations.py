"""RELATIVE semantics, incomplete-image refusal and transactional boundaries."""
import copy
import struct
import unittest

from ps5lab.elf_relocations import relocation_plan,DeclaredRelocationImage


def fixture():
    c=dict(program_headers=[dict(type=1,index=1,vaddr=0x1000,offset=0,filesz=16,memsz=32,flags=6)],
           relocations=[dict(target=0x1000,type=8,symbol=0,addend=0x1234),
                        dict(target=0x1018,type=8,symbol=0,addend=0x5678)])
    return c,bytes(16)


class RelocationTests(unittest.TestCase):
    def test_applies_signed_addend_and_explicit_bias_without_changing_source(self):
        c,d=fixture();c['relocations'][0]['addend']=-0x1000
        image=DeclaredRelocationImage(c,d,bias=0x2000)
        self.assertEqual(struct.unpack('<Q',image.read(0x3000,8))[0],0x1000)
        self.assertEqual(struct.unpack('<Q',image.read(0x3018,8))[0],0x7678)
        self.assertEqual(d,bytes(16));self.assertFalse(image.runtime_compatible)

    def test_end_of_segment_has_no_ownership_even_within_hardware_page(self):
        c,d=fixture();c['relocations'].append(dict(target=0x1020,type=8,symbol=0,addend=0x9999))
        p=relocation_plan(c,d);self.assertEqual((p['covered'],p['unresolved']),(2,1))
        with self.assertRaisesRegex(ValueError,'Incomplete relocation contract'):DeclaredRelocationImage(c,d)
        image=DeclaredRelocationImage(c,d,scope='declared-only-analysis')
        self.assertFalse(image.plan['complete']);self.assertEqual(len(image.images[1]),32)
        with self.assertRaises(ValueError):image.read(0x1020,8)

    def test_crossing_declared_boundary_and_overlapping_writes_rejected(self):
        c,d=fixture();c['relocations'][1]['target']=0x101c
        self.assertFalse(relocation_plan(c,d)['complete'])
        c['relocations'][1]['target']=0x1004
        with self.assertRaisesRegex(ValueError,'Overlapping owners'):relocation_plan(c,d)

    def test_file_zero_fill_boundary_uses_only_declared_zero_bytes(self):
        c,d=fixture();c['relocations']=[dict(target=0x100c,type=8,symbol=0,addend=0x123456789abcdef)]
        image=DeclaredRelocationImage(c,d)
        self.assertEqual(image.plan['records'][0]['source_kind'],'file/zero-fill boundary')
        self.assertEqual(image.read(0x100c,8),struct.pack('<Q',0x123456789abcdef))
        self.assertEqual(image.read(0x1014,12),bytes(12))

    def test_executable_or_unsupported_late_record_never_produces_image(self):
        c,d=fixture();original=copy.deepcopy(c);c['relocations'][1]['symbol']=1
        with self.assertRaises(ValueError):DeclaredRelocationImage(c,d)
        self.assertEqual(d,bytes(16));self.assertEqual(c['program_headers'],original['program_headers'])
        c,d=fixture();c['program_headers'][0]['flags']=5
        with self.assertRaisesRegex(ValueError,'Executable relocation'):DeclaredRelocationImage(c,d)

    def test_moved_destination_collision_checks_runtime_coordinate(self):
        c,d=fixture()
        with self.assertRaisesRegex(ValueError,'another memory owner'):
            relocation_plan(c,d,bias=0x2000,occupied=[dict(start=0x301c,end=0x3028,role='preload')])
        self.assertTrue(relocation_plan(c,d,bias=0x2000,occupied=[dict(start=0x1020,end=0x1030)])['complete'])

    def test_bad_bias_wrap_and_source_extent_fail_closed(self):
        c,d=fixture()
        for bias in (1,-0x2000,1<<64):
            with self.assertRaises(ValueError):relocation_plan(c,d,bias)
        c['program_headers'][0]['filesz']=100
        with self.assertRaises(ValueError):relocation_plan(c,d)
        c,d=fixture();c['program_headers'][0]['memsz']=0xffff800000000001-0x1000
        with self.assertRaisesRegex(ValueError,'canonical hole'):relocation_plan(c,d)
