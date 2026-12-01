"""Adversarial inputs for the independent walker and recovered MPBS fields."""
import copy
import struct
import unittest
from ps5lab.early_paging import (PhysicalCapture,CaptureMissing,canonical,walk,walk_range,
    inventory,audit_allocations,vm_interior,parse_mpbs,NX)


def fixture():
    raw=bytearray(6*4096);base=0x200000
    def entry(page,index,value):struct.pack_into('<Q',raw,page*4096+index*8,value)
    entry(0,256,(base+4096)|7);entry(1,0,(base+8192)|7)
    entry(2,0,(base+12288)|7);entry(3,0,0x600000|7)
    entry(3,1,0x601000|5|NX);entry(2,1,0x400000|0x87)
    entry(1,1,0x40000000|0x87)
    state=dict(cr0=0x80010033,cr3=base,cr4=0x20,efer=0xd00)
    return raw,state,entry


class EarlyPagingTests(unittest.TestCase):
    def run_walk(self,mutate=None,va=0xffff800000000123,**kwargs):
        raw,state,entry=fixture()
        if mutate:mutate(raw,state,entry)
        return walk(PhysicalCapture([(0x200000,raw)]).read,va,state,40,**kwargs)

    def test_canonical_holes_and_unsigned_bounds(self):
        for address in (0,0x7fffffffffff,0xffff800000000000,(1<<64)-1):self.assertTrue(canonical(address))
        for address in (-1,1<<64,0x800000000000,0xffff000000000000):self.assertFalse(canonical(address))
        self.assertTrue(canonical(0xff00000000000000,57))

    def test_exact_four_level_walk_and_physical_offset(self):
        r=self.run_walk();self.assertEqual(r['physical_address'],0x600123)
        self.assertEqual([x['index'] for x in r['steps']],[256,0,0,0])
        self.assertEqual([x['entry_physical'] for x in r['steps']],[0x200800,0x201000,0x202000,0x203000])

    def test_root_absence_is_not_translation_success(self):
        r=self.run_walk(lambda raw,s,e:e(0,256,0));self.assertEqual(r['status'],'not_present')
        self.assertFalse(r['translation_present']);self.assertIsNone(r['physical_address'])

    def test_missing_capture_is_unknown_not_a_zero_entry(self):
        r=self.run_walk(lambda raw,s,e:e(0,256,0x300003));self.assertEqual(r['status'],'capture_missing')
        self.assertNotIn('exception',r)

    def test_reserved_physical_address_bit(self):
        r=self.run_walk(lambda raw,s,e:e(3,0,(1<<40)|0x600003));self.assertEqual((r['status'],r['error_code']),('reserved_bit',9))

    def test_nx_without_nxe_is_reserved(self):
        r=self.run_walk(lambda raw,s,e:e(3,0,0x600003|NX))
        self.assertTrue(r['access_allowed'])
        r=self.run_walk(lambda raw,s,e:(s.update(efer=0x500),e(3,0,0x600003|NX)))
        self.assertEqual(r['status'],'reserved_bit')

    def test_noncanonical_is_gp_not_pf(self):
        r=self.run_walk(va=0xffff000000000000);self.assertEqual((r['exception'],r['error_code'],r['steps']),(13,0,[]))

    def test_write_protection_accumulates_across_parents(self):
        r=self.run_walk(lambda raw,s,e:e(0,256,0x201005),access='write')
        self.assertEqual((r['status'],r['error_code']),('protection',3))

    def test_supervisor_wp_zero_does_not_authorize_user_write(self):
        mutate=lambda raw,s,e:(s.update(cr0=0x80000033),e(3,0,0x600005))
        self.assertTrue(self.run_walk(mutate,access='write')['access_allowed'])
        self.assertEqual(self.run_walk(mutate,access='write',cpl=3)['error_code'],7)

    def test_user_denied_by_supervisor_parent(self):
        r=self.run_walk(lambda raw,s,e:e(1,0,0x202003),cpl=3)
        self.assertEqual((r['status'],r['error_code']),('protection',5))

    def test_nx_accumulates_from_parent(self):
        r=self.run_walk(lambda raw,s,e:e(1,0,0x202007|NX),access='execute')
        self.assertEqual((r['status'],r['error_code']),('protection',17))

    def test_two_megabyte_leaf_pat_and_offset(self):
        r=self.run_walk(lambda raw,s,e:e(2,1,0x400000|0x1087),va=0xffff800000201234)
        self.assertEqual((r['physical_address'],r['page_size'],r['pat']),(0x401234,2<<20,True))

    def test_large_page_reserved_low_bits(self):
        r=self.run_walk(lambda raw,s,e:e(2,1,0x402087),va=0xffff800000201234)
        self.assertEqual(r['status'],'reserved_bit')

    def test_one_gigabyte_feature_gate(self):
        va=0xffff800040012345
        r=self.run_walk(va=va);self.assertEqual((r['physical_address'],r['page_size']),(0x40012345,1<<30))
        self.assertEqual(self.run_walk(va=va,support_1g=False)['status'],'reserved_bit')

    def test_ps_reserved_in_pml4(self):
        self.assertEqual(self.run_walk(lambda raw,s,e:e(0,256,0x201087))['status'],'reserved_bit')

    def test_cr3_flags_pcid_and_reserved_bits(self):
        self.assertTrue(self.run_walk(lambda raw,s,e:s.update(cr3=0x200018))['access_allowed'])
        with self.assertRaises(ValueError):self.run_walk(lambda raw,s,e:s.update(cr3=0x200001))
        self.assertTrue(self.run_walk(lambda raw,s,e:s.update(cr3=0x200123,cr4=0x20020))['access_allowed'])

    def test_disabled_paging_or_unmodeled_protection_refused(self):
        for name,value in [('cr0',0x10033),('efer',0x900),('cr4',0x100020)]:
            with self.subTest(name=name),self.assertRaises(ValueError):self.run_walk(lambda raw,s,e:s.update({name:value}))

    def test_five_level_canonical_geometry(self):
        raw,state,entry=fixture();state['cr3']=0x204000;state['cr4']|=1<<12
        entry(4,511,0x200007)
        r=walk(PhysicalCapture([(0x200000,raw)]).read,0xffff800000000123,state,40)
        self.assertEqual(r['physical_address'],0x600123);self.assertEqual(len(r['steps']),5)

    def test_cross_page_access_checks_second_page(self):
        raw,state,entry=fixture();read=PhysicalCapture([(0x200000,raw)]).read
        self.assertEqual(len(walk_range(read,0xffff800000000ffc,8,state,40)['parts']),2)
        self.assertFalse(walk_range(read,0xffff800000000ffc,8,state,40,access='write')['allowed'])

    def test_capture_overlap_rejected(self):
        with self.assertRaises(ValueError):PhysicalCapture([(0,b'ab'),(1,b'c')])

    def test_vm_boundaries_and_mixed_page_exclusion(self):
        self.assertEqual(vm_interior(1,0x8001),(0x4000,0x8000))
        self.assertIsNone(vm_interior(0x4001,0x8000))
        self.assertEqual(vm_interior(0x4000,0x8000),(0x4000,0x8000))

    def test_loader_ownership_rejects_unexpected_alias_or_permissions(self):
        leaf=dict(va=0x1000,end=0x2000,pa=0x6000,size=4096,writable=False,user=False,executable=True)
        want={0x1000:dict(pa=0x6000,writable=False,executable=True)}
        self.assertTrue(audit_allocations([leaf],want,[(0,0x10000)],[])['passed'])
        for actual,ram,forbidden in [([dict(leaf,writable=True)],[(0,0x10000)],[]),
                ([leaf,dict(leaf,va=0x2000,end=0x3000)],[(0,0x10000)],[]),
                ([leaf],[(0,0x6000)],[]),([leaf],[(0,0x10000)],[(0x6001,0x6002)])]:
            with self.assertRaises(ValueError):audit_allocations(actual,want,ram,forbidden)

    def test_mpbs_zero_buffer_and_marker_are_not_authenticity(self):
        fields=[dict(offset=0x6c4,size=8,consumer_rip=0xffffffff808c483f),dict(offset=0x1154,size=8)]
        r=parse_mpbs(bytes(4096),fields);self.assertFalse(r['signature_matches']);self.assertFalse(r['syntactically_complete'])
        self.assertEqual(r['layout_minimum_bytes'],0x115c);self.assertEqual(len(r['missing']),1)
        raw=bytearray(0x115c);raw[4:8]=b'MPBS';r=parse_mpbs(raw,fields)
        self.assertTrue(r['syntactically_complete']);self.assertFalse(r['authenticated'])

    def test_inventory_matches_leaf_geometry(self):
        raw,state,entry=fixture();r=inventory(PhysicalCapture([(0x200000,raw)]).read,state,40)
        self.assertEqual([x['size'] for x in r['leaves']],[4096,4096,2<<20,1<<30])

    def test_known_opaque_copy_extent_is_supported_without_invented_header(self):
        raw=bytearray(4096);raw[4:8]=b'MPBS'
        r=parse_mpbs(raw,[dict(offset=0x744,size=0x800,consumer_rip=0xffffffff808c44de)])
        self.assertEqual(r['layout_minimum_bytes'],0xf44)
        self.assertEqual(len(bytes.fromhex(r['values'][0]['bytes_hex'])),2048)
        self.assertFalse(r['authenticated'])


if __name__=='__main__':unittest.main()
