"""Adversarial independent fixtures for the EFI/16K ownership contract."""
import copy
import struct
import unittest

from ps5lab.efi_vm import (LIMIT, VM_PAGE, e820_wire, efi_wire, flatview,
    verify_topology, vm_inward, native_insert_model, validate_native_efi,
    carve_high, preload_wire, union, vm_metadata_dry_run, allocation_owners,
    table_leaves, verify_table_extension)


def wire(rows, stride=48):
    data = b''.join(struct.pack('<II4Q', kind,0,start,0,(end-start)//4096,attr)+bytes(stride-40)
                    for start,end,kind,attr in rows)
    return struct.pack('<QQI',len(data),stride,1)+bytes(12)+data


def fixture():
    e = e820_wire(struct.pack('<IQQI',20,0,0x20000000,1))
    d = efi_wire(wire([(0,0x20000000,7,8)]))
    f = [dict(start=0,end=0x20000000,kind='ram',name='pc.ram')]
    return e,d,f,0x20000000,[]


def owner_fixture():
    base=0xffffffff80000000
    c=dict(program_headers=[dict(type=1,index=1,vaddr=base+0x4000,filesz=0x4000,memsz=0x5001)],
           relocations=[dict(target=base+0x9008,target_in_declared_load_memory=False)])
    mappings=[dict(va=base+a,pa=a,size=n,role=role) for a,n,role in
              ((0x10000,0x1000,'env'),(0x11000,0x1000,'preload'),(0x12000,0x4000,'stack'),(0x16000,0x4000,'DPCPU'))]
    p=dict(words=dict(window_word=0,physical_delta=0),
        segment_mapping=dict(segments=[dict(index=1,staging_physical=0x4000,memory_bytes=0x5001,link_vaddr=base+0x4000)]),
        physical_reservations=[dict(start=a,end=b,efi_type=k,role=role) for a,b,k,role in
            ((0,0x4000,0,'low'),(0x4000,0xa000,2,'image'),(0xa000,0x10000,0,'quarantine'),(0x10000,0x1a000,2,'metadata'))],
        mappings=mappings,quarantine_pa_start=0xa000,quarantine_va_end=base+0x10000,quarantine_pa_end=0x10000,
        environment_pa=0x10000,reservation_end=0x12000,module_page=0x11000,module_pfn=0x11,end_pfn=0x12)
    recs={3:0x4000,4:0x5001,0x8008:0x12000,0x8006:0x10000}
    raw=b''.join(struct.pack('<IIQ',t,8,v) for t,v in recs.items())+struct.pack('<II',0x9004,0)+bytes(8)
    return c,p,raw


def tables_fixture():
    root=0x200000
    raw=bytearray(4*4096)
    for n in range(3):struct.pack_into('<Q',raw,n*4096,(root+(n+1)*4096)|3)
    struct.pack_into('<Q',raw,3*4096+4*8,0x8000|3|(1<<63))
    return root,raw


class EfiVmTests(unittest.TestCase):
    def test_flatview_selects_system_by_name_after_reordering(self):
        text='FlatView #0\n AS "I/O", root: io\n  00000000-ffffffff (prio 0, i/o): ports\n'
        system=' AS "memory", root: system\n  00001000-00003fff (prio 0, ram): pc.ram\n'
        self.assertEqual(flatview(text+'FlatView #9\n'+system),[dict(start=0x1000,end=0x4000,kind='ram',name='pc.ram')])
        with self.assertRaises(ValueError):flatview(text)
        with self.assertRaises(ValueError):flatview(text+'FlatView #9\n'+system+'FlatView #10\n'+system)

    def test_exact_512m_boundary(self):
        r = verify_topology(*fixture())
        self.assertEqual(r['conservative_vm_free_pages'],32768)
        self.assertEqual(r['vm_16k'][-1]['end'],0x20000000)
        self.assertEqual(vm_inward(0,0x20000000),(0,0x20000000))

    def test_4k_reserved_inside_16k_never_exposed(self):
        e,_,f,ram,_ = fixture()
        d = efi_wire(wire([(0,0x1000,7,8),(0x1000,0x2000,2,8),(0x2000,ram,7,8)]))
        owners = [dict(start=0x1000,end=0x2000,efi_type=2,role='one reserved HW page')]
        r = verify_topology(e,d,f,ram,owners)
        self.assertEqual(r['conservative_vm_free_ranges'],[(0x4000,ram)])
        self.assertEqual(r['partial_vm_bytes_withheld'],0x3000)
        self.assertEqual(r['vm_16k'][0]['state'],'mixed-reserved-page')

    def test_reserved_hole_straddles_two_vm_pages(self):
        e,_,f,ram,_ = fixture()
        d = efi_wire(wire([(0,0x3000,7,8),(0x3000,0x5000,2,8),(0x5000,ram,7,8)]))
        r = verify_topology(e,d,f,ram,[dict(start=0x3000,end=0x5000,efi_type=2,role='boundary hole')])
        self.assertEqual(r['conservative_vm_free_ranges'],[(0x8000,ram)])
        self.assertEqual(r['partial_vm_bytes_withheld'],0x6000)

    def test_consecutive_descriptors_do_not_lose_shared_vm_page(self):
        args=list(fixture()); args[1]=efi_wire(wire([(0,0x1000,7,8),(0x1000,args[3],7,8)]))
        r=verify_topology(*args)
        self.assertEqual(r['conservative_vm_free_ranges'],[(0,args[3])])
        self.assertEqual(r['partial_vm_bytes_withheld'],0)

    def test_same_and_different_type_overlap_rejected(self):
        for kind in (7,2,0):
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError,'Overlapping'):
                efi_wire(wire([(0,0x4000,7,8),(0x3000,0x8000,kind,8)]))

    def test_e820_overlap_and_truncation(self):
        raw=struct.pack('<IQQI',20,0,0x4000,1)
        for bad in (raw+raw,raw[:-1],raw+b'\x01'):
            with self.assertRaises(ValueError):e820_wire(bad)

    def test_descriptor_geometry_and_nonzero_pages(self):
        good=bytearray(wire([(0,0x1000,7,8)]))
        for offset,value in ((8,0),(8,41),(0,47),(32+24,0),(32+8,1),(32+16,0x1000)):
            bad=good[:];struct.pack_into('<Q',bad,offset,value)
            with self.subTest(offset=offset,value=value), self.assertRaises(ValueError):efi_wire(bad)

    def test_native_end_must_fit_u64_not_wrap_to_zero(self):
        raw=bytearray(wire([(0,0x1000,7,8)]))
        struct.pack_into('<Q',raw,40,LIMIT-4096)
        with self.assertRaisesRegex(ValueError,'wrapping'):efi_wire(raw)
        struct.pack_into('<Q',raw,40,0)
        struct.pack_into('<Q',raw,56,1<<52)
        with self.assertRaisesRegex(ValueError,'wrapping'):efi_wire(raw)
        with self.assertRaisesRegex(ValueError,'roundup overflow'):vm_inward(LIMIT-8192,LIMIT-1)

    def test_ram_beyond_measured_boundary(self):
        args=list(fixture());args[1]=efi_wire(wire([(0,args[3]+4096,7,8)]))
        with self.assertRaisesRegex(ValueError,'nonexistent'):verify_topology(*args)

    def test_e820_ram_requires_writable_flatview(self):
        args=list(fixture());args[2][0]['kind']='rom'
        with self.assertRaisesRegex(ValueError,'writable FlatView'):verify_topology(*args)

    def test_unexplained_ram_hole_rejected(self):
        args=list(fixture());args[1]=efi_wire(wire([(0,0x4000,7,8),(0x8000,args[3],7,8)]))
        with self.assertRaisesRegex(ValueError,'Unexplained EFI hole'):verify_topology(*args)

    def test_real_memory_hole_remains_unmapped(self):
        e=e820_wire(struct.pack('<IQQI',20,0,0x4000,1)+struct.pack('<IQQI',20,0x8000,0x8000,1))
        d=efi_wire(wire([(0,0x4000,7,8),(0x8000,0x10000,7,8)]))
        f=[dict(start=a,end=b,kind='ram',name='pc.ram') for a,b in ((0,0x4000),(0x8000,0x10000))]
        r=verify_topology(e,d,f,0x10000,[])
        self.assertEqual(r['conservative_vm_free_pages'],3)
        self.assertTrue(any(x['state']=='unmapped-hole' for x in r['normalized']))

    def test_partial_mmio_page_is_reserved_not_ram(self):
        e,d,f,ram,owners=fixture()
        f.append(dict(start=0xfed00000,end=0xfed00400,kind='i/o',name='hpet'))
        d+=efi_wire(wire([(0xfed00000,0xfed01000,11,1)]))
        r=verify_topology(e,d,f,ram,owners)
        self.assertEqual(r['conservative_vm_free_pages'],32768)
        self.assertTrue(any(x['start']==0xfed00400 and x['flatview'] is None for x in r['normalized']))
        d[-1]['end']+=4096
        with self.assertRaisesRegex(ValueError,'Unobserved MMIO'):verify_topology(e,d,f,ram,owners)

    def test_nonusable_e820_cannot_be_conventional(self):
        e,d,f,ram,owners=fixture();e[0]['type']=2
        with self.assertRaisesRegex(ValueError,'nonusable'):verify_topology(e,d,f,ram,owners)

    def test_owner_cannot_be_advertised_free_or_aliased(self):
        args=list(fixture());args[4]=[dict(start=0x1000,end=0x2000,role='stack',efi_type=2)]
        with self.assertRaisesRegex(ValueError,'Conventional EFI'):verify_topology(*args)
        args[4]*=2
        with self.assertRaisesRegex(ValueError,'Overlapping'):verify_topology(*args)

    def test_loader_descriptor_needs_owner(self):
        args=list(fixture());args[1][0]['type']=2
        with self.assertRaisesRegex(ValueError,'no allocation owner'):verify_topology(*args)

    def test_native_filter_ignores_runtime_and_acpi_for_ram(self):
        self.assertTrue(validate_native_efi(wire([(0,0x1000,1,8),(0x1000,0x2000,4,8),(0x4000,0x5000,7,8)])))
        self.assertEqual(native_insert_model([(1,4),(4,8)])['ranges'],[[1,8]])

    def test_native_prepend_bridge_is_not_full_union(self):
        r=native_insert_model([(0x1000,0x2000),(0x3000,0x4000),(0x2000,0x3000)])
        self.assertEqual(r['ranges'],[[0x1000,0x2000],[0x2000,0x4000]])
        self.assertEqual(union(r['ranges']),[(0x1000,0x4000)])

    def test_native_overlap_success_is_not_validation(self):
        r=native_insert_model([(0x1000,0x4000),(0x2000,0x3000)])
        self.assertEqual(r['events'][-1],'overlap-ignored-success')
        self.assertEqual(r['ranges'],[[0x1000,0x4000]])

    def test_native_capacity_reserves_empty_sentinel(self):
        self.assertEqual(len(native_insert_model([(i*4+1,i*4+2) for i in range(14)])['ranges']),14)
        with self.assertRaisesRegex(ValueError,'14 ranges'):
            native_insert_model([(i*4+1,i*4+2) for i in range(15)])

    def test_auxiliary_acpi_capacity(self):
        for n in (9,10):
            raw=wire([(i*0x2000,i*0x2000+4096,9+i%2,8) for i in range(n)])
            if n==9:self.assertTrue(validate_native_efi(raw))
            else:
                with self.assertRaisesRegex(ValueError,'ACPI map capacity'):validate_native_efi(raw)

    def test_carve_exact_fit_alignment_padding_and_failure(self):
        ranges=[(0x4000,0x10000)]
        old=copy.deepcopy(ranges)
        self.assertEqual(carve_high(ranges,0xc000)['remaining'],[])
        split=carve_high(ranges,0x1000)
        self.assertEqual((split['start'],split['end']),(0xc000,0xd000))
        self.assertEqual(split['remaining'],[[0x4000,0xc000],[0xd000,0x10000]])
        self.assertEqual(ranges,old)
        for size,align in ((0,0x4000),(1,3),(0x10000,0x4000)):
            with self.assertRaises(ValueError):carve_high(ranges,size,align)

    def test_preload_bounds_and_duplicates(self):
        raw=struct.pack('<IIQ',0x8008,8,0x1000)+bytes(8)
        self.assertEqual(preload_wire(raw)[0x8008],struct.pack('<Q',0x1000))
        for bad in (raw[:-1],raw[:-8]+raw,raw+bytes(8)):
            with self.assertRaises(ValueError):preload_wire(bad)

    def test_flatview_address_space_and_inclusive_end(self):
        raw='FlatView #0\n  00000000-00003fff (prio 0, ram): pc.ram\nFlatView #1\n  00000000-ffffffff (prio 0, i/o): other\n'
        self.assertEqual(flatview(raw),[dict(start=0,end=0x4000,kind='ram',name='pc.ram')])
        with self.assertRaises(ValueError):flatview('')

    def test_vm_metadata_sparse_page_count_and_high_pfn_are_different(self):
        r=vm_metadata_dry_run([(0x4000,0x10000),(0x1000000,0x2000000)])
        self.assertEqual(r['input_pages'],1027)
        self.assertEqual(r['max_end_pfn'],2048)
        self.assertEqual(r['record_bytes'],1027*120)
        self.assertEqual(r['bitmap_bytes'],0x4000)
        self.assertEqual(r['page_record_range'][0]%0x4000,0)
        self.assertFalse(r['committed_allocation'])

    def test_vm_metadata_exact_record_roundup_and_insufficient_ram(self):
        r=vm_metadata_dry_run([(0x4000,0x200000)])
        self.assertEqual(r['rounded_record_bytes'],0x4000)
        with self.assertRaisesRegex(ValueError,'cannot fit'):vm_metadata_dry_run([(0x4000,0x8000)])
        with self.assertRaisesRegex(ValueError,'whole VM'):vm_metadata_dry_run([(0x1000,0x10000)])

    def test_vm_metadata_32bit_bitmap_overflow_is_rejected(self):
        with self.assertRaisesRegex(ValueError,'overflow'):
            vm_metadata_dry_run([(0x4000,1<<60)])

    def test_vm_metadata_uses_dump_max_end_and_not_free_byte_sum(self):
        r=vm_metadata_dry_run([(0x4000,0x200000)],[(0,1<<32)])
        self.assertEqual(r['input_pages'],127)
        self.assertEqual(r['max_end_pfn'],1<<18)
        self.assertEqual(r['bitmap_bytes'],0x8000)

    def test_topology_rejects_unbounded_ram_input(self):
        args=list(fixture());args[3]=1<<60
        with self.assertRaisesRegex(ValueError,'RAM boundary'):verify_topology(*args)

    def test_unknown_page_slack_and_external_rela_never_become_elf_ownership(self):
        c,p,raw=owner_fixture();owners,_=allocation_owners(c,p,raw)
        slack=next(r for r in owners if r['start']==0x9001)
        self.assertTrue(slack['unknown']);self.assertEqual(slack['end'],0xa000)
        c['relocations'][0]['target']=0xffffffff80011000
        with self.assertRaisesRegex(ValueError,'escapes unknown'):allocation_owners(c,p,raw)

    def test_kernel_and_preload_coordinate_sensitivity(self):
        for field in ('module_pfn','end_pfn'):
            c,p,raw=owner_fixture();p[field]+=1
            with self.assertRaisesRegex(ValueError,'PFN'):allocation_owners(c,p,raw)
        c,p,raw=owner_fixture();p['segment_mapping']['segments'][0]['staging_physical']+=4096
        with self.assertRaisesRegex(ValueError,'placement mismatch'):allocation_owners(c,p,raw)
        c,p,raw=owner_fixture();raw=bytearray(raw);struct.pack_into('<Q',raw,8,0x8000)
        with self.assertRaisesRegex(ValueError,'Preload pointer'):allocation_owners(c,p,raw)

    def test_stack_and_dpcpu_alias_is_rejected(self):
        c,p,raw=owner_fixture()
        p['mappings'][-1]['pa']-=0x4000;p['mappings'][-1]['va']-=0x4000
        with self.assertRaisesRegex(ValueError,'Overlapping'):allocation_owners(c,p,raw)

    def test_page_table_extension_preserves_all_old_pages_and_permissions(self):
        root,old=tables_fixture();new=old[:]
        struct.pack_into('<Q',new,3*4096+8*8,0xc000|3|(1<<63))
        mapping=[dict(va=0x8000,pa=0xc000,size=4096)]
        self.assertEqual(verify_table_extension(old,new,root,mapping,(0x10000,0x14000))['new_pages'],1)
        struct.pack_into('<Q',new,3*4096+4*8,0x8000|3)
        with self.assertRaisesRegex(ValueError,'Previously mapped'):verify_table_extension(old,new,root,mapping,(0x10000,0x14000))

    def test_page_table_pointer_cycle_bounds_and_effective_permissions(self):
        root,raw=tables_fixture()
        struct.pack_into('<Q',raw,0,(root+4096)|1)
        self.assertFalse(table_leaves(raw,root)[0x4000]['writable'])
        for pointer in (root,root+len(raw),root+4096+128):
            broken=raw[:];struct.pack_into('<Q',broken,0,pointer|3)
            with self.assertRaises(ValueError):table_leaves(broken,root)

    def test_reserved_descriptor_cache_attributes_checked(self):
        e,d,f,ram,_=fixture();d[0]['type']=0;d[0]['attributes']=1
        with self.assertRaisesRegex(ValueError,'reserved attributes'):
            verify_topology(e,d,f,ram,[dict(start=0,end=ram,efi_type=0,role='reserved')])


if __name__=='__main__':unittest.main()
