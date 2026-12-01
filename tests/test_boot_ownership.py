"""Byte ownership and memory-map collision regressions, independent fixtures."""
import copy
import unittest

from ps5lab.boot_ownership import disjoint_ranges,validate_preload_layout,ownership_map
from ps5lab.efi_guest_map import build_efi


def fixture():
    c=dict(program_headers=[dict(type=1,index=1,vaddr=0x1000,filesz=0x801,memsz=0x901)],relocations=[])
    p=dict(words=dict(window_word=0,physical_delta=0),ram_bytes=32<<20,
        mappings=[dict(va=0xffffffff80010000,pa=0x10000,size=4096,role='metadata')],
        physical_reservations=[dict(start=0x10000,end=0x11000,efi_type=2,role='metadata')],
        module_pfn=0x10,module_page=0x10000,end_pfn=0x11,reservation_end=0x11000,
        quarantine_va_end=0x3000,environment_va=0xffffffff80010000,
        quarantine_pa_end=0x10000,environment_pa=0x10000)
    return c,p


class OwnershipTests(unittest.TestCase):
    def test_equal_efi_types_still_cannot_alias_allocations(self):
        e820=[dict(base=0,end=32<<20,length=32<<20,type=1)]
        reservations=[dict(start=0x100000,end=0x102000,efi_type=2,role='loader'),
                      dict(start=0x101000,end=0x103000,efi_type=2,role='page tables')]
        with self.assertRaisesRegex(ValueError,'Overlapping owners'):
            build_efi(e820,32<<20,reservations)

    def test_adjacent_owners_are_valid_and_inputs_unchanged(self):
        rows=[dict(start=8,end=16,role='b'),dict(start=0,end=8,role='a')];old=copy.deepcopy(rows)
        self.assertEqual([r['role'] for r in disjoint_ranges(rows)],['a','b'])
        self.assertEqual(rows,old)
        for a,b in ((-1,8),(8,8),(8,1),(0,(1<<64)+1)):
            with self.assertRaises(ValueError):disjoint_ranges([dict(start=a,end=b)])

    def test_pointer_conversion_and_pfn_mismatch_rejected(self):
        c,p=fixture();self.assertTrue(validate_preload_layout(c,p))
        for field in ('module_pfn','end_pfn'):
            bad=copy.deepcopy(p);bad[field]+=1
            with self.assertRaises(ValueError):validate_preload_layout(c,bad)
        p['mappings'][0]['va']+=4096
        with self.assertRaisesRegex(ValueError,'pointer conversion'):validate_preload_layout(c,p)

    def test_page_slack_is_mapped_but_not_owned_relocation_space(self):
        c,p=fixture();m=ownership_map(c,p)
        slack=next(r for r in m['virtual_ranges'] if r['ownership']=='unknown' and r['mapped_in_baseline'])
        self.assertEqual((slack['start'],slack['end']),(0x1901,0x2000))
        self.assertFalse(slack['relocation_writes_permitted'])

    def test_relocation_collision_with_preload_allocation_is_rejected(self):
        c,p=fixture();c['relocations']=[dict(target=p['mappings'][0]['va']-4)]
        with self.assertRaisesRegex(ValueError,'relocation destination'):validate_preload_layout(c,p)

    def test_dpcpu_and_missing_reservation_fail_before_handoff(self):
        c,p=fixture();p['mappings'][0]['pa']=p['ram_bytes']
        with self.assertRaisesRegex(ValueError,'actual RAM'):validate_preload_layout(c,p)
        c,p=fixture();p['physical_reservations']=[]
        with self.assertRaisesRegex(ValueError,'owning physical reservation'):validate_preload_layout(c,p)
        c,p=fixture();p['physical_reservations'].append(dict(start=0x2000,end=0x3000,efi_type=2,role='page tables'))
        p['mappings'][0].update(pa=0x2000,va=0xffffffff80002000)
        with self.assertRaisesRegex(ValueError,'earlier memory owner'):validate_preload_layout(c,p)
