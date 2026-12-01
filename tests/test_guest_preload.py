"""Independent map/ISA fixtures for the new, bounded preload experiment."""
import json
from pathlib import Path
import struct
import tracemalloc
import unittest

from ps5lab.efi_guest_map import parse_e820,build_efi
from ps5lab.preload_metadata import parse_efi_map,parse_preload
from ps5lab.globe_preload import map_ranges,prepare_preload,CR3_ARENA_RESERVATION,validate_native_cr3_reservation
from ps5lab.globe_entry_probe import make_tables,walk,NX,KERNEL
from ps5lab.elf_contract import inspect_elf64
from ps5lab.x86_effects import predict,verify,Dependency
from test_globe_handoff import decode,state

ROOT=Path(__file__).resolve().parents[1]


class GuestMapTests(unittest.TestCase):
    def test_opt_in_high_ram_respects_pci_hole_and_total_capacity(self):
        rows=[dict(base=0,end=3<<30,length=3<<30,type=1),dict(base=4<<30,end=17<<30,length=13<<30,type=1)]
        with self.assertRaises(ValueError):build_efi(rows,16<<30,[])
        _,desc=build_efi(rows,16<<30,[],allow_high_ram=True)
        self.assertEqual(sum(x['pages']*4096 for x in desc if x['type']==7),16<<30)
        self.assertFalse(any(x['physical']<4<<30 and 3<<30<x['end'] for x in desc))
        with self.assertRaises(ValueError):build_efi(rows,8<<30,[],allow_high_ram=True)
        with self.assertRaises(ValueError):build_efi(rows,16<<30,[dict(start=3<<30,end=(3<<30)+4096,efi_type=2,role='unbacked')],allow_high_ram=True)

    def test_e820_bounds_overlap_and_extended_records(self):
        raw=struct.pack('<IQQI',20,0,0x9fc00,1)+struct.pack('<IQQII',24,0x9fc00,0x400,2,1)
        self.assertEqual(parse_e820(raw)[1]['end'],0xa0000)
        for bad in (raw[:-1],struct.pack('<IQQI',20,0xfffffffffffff000,0x2000,1),
                    struct.pack('<IQQI',20,0,4096,1)*2):
            with self.assertRaises(ValueError):parse_e820(bad)

    def test_partial_ram_page_never_advertised_free_and_mmio_is_not_ram(self):
        rows=[dict(base=0,length=0x9fc00,end=0x9fc00,type=1),dict(base=0x9fc00,length=0x400,end=0xa0000,type=2),
              dict(base=0x100000,length=0x1f00000,end=0x2000000,type=1)]
        payload,desc=build_efi(rows,32<<20,[dict(start=0xfec00000,end=0xfec01000,efi_type=11,role='fixture IOAPIC')])
        decoded=parse_efi_map(payload)
        self.assertEqual(len(decoded['entries']),len(desc))
        self.assertTrue(any(d['physical']==0x9f000 and d['type']==0 for d in desc))
        self.assertTrue(any(d['physical']==0xfec00000 and d['type']==11 for d in desc))
        self.assertTrue(all(d['end']<=32<<20 for d in desc if d['type']==7))

    def test_large_pci_reservation_uses_intervals_and_no_phantom_ram(self):
        rows=[dict(base=0,length=32<<20,end=32<<20,type=1),
              dict(base=0xfd00000000,length=0x300000000,end=0x10000000000,type=2)]
        tracemalloc.start()
        try:payload,desc=build_efi(rows,32<<20,[]);_,peak=tracemalloc.get_traced_memory()
        finally:tracemalloc.stop()
        self.assertEqual(len(desc),2);self.assertLess(peak,1<<20)
        self.assertEqual(desc[1]['type'],0)
        rows[0]['end']=64<<20
        with self.assertRaises(ValueError):build_efi(rows,32<<20,[])

    def test_loader_reservations_reject_firmware_and_conflicting_regions(self):
        rows=[dict(base=0,length=16<<20,end=16<<20,type=1),dict(base=16<<20,length=16<<20,end=32<<20,type=2)]
        with self.assertRaises(ValueError):build_efi(rows,32<<20,[dict(start=16<<20,end=17<<20,efi_type=2,role='bad loader')])
        with self.assertRaises(ValueError):build_efi(rows,32<<20,[dict(start=0x100000,end=0x102000,efi_type=2,role='a'),dict(start=0x101000,end=0x103000,efi_type=0,role='b')])

    def test_extra_mapping_preserves_old_tables_and_nx(self):
        old,mapping=make_tables(dict(segments=[]),512)
        blob,m=map_ranges(old,mapping,[dict(va=0xffffffff84754000,pa=0x14544000,size=8192,role='fixture')])
        self.assertFalse(walk(old,0xffffffff84754000)['present'])
        got=walk(blob,0xffffffff84755001)
        self.assertEqual(got['physical'],0x14545001);self.assertTrue(got['steps'][-1]['entry']&NX)
        with self.assertRaises(ValueError):map_ranges(blob,m,[dict(va=0xffffffff84755000,pa=0x14545000,size=4096,role='overlap')])
        for va,pa in ((0x800000000000,0x300000),(0xffffffff84756000,0x14545000),
                      (0xfffffffffffff000,1<<52)):
            with self.assertRaises(ValueError):map_ranges(blob,m,[dict(va=va,pa=pa,size=4096,role='invalid/alias')])

    def test_actual_plan_is_separate_from_all_known_rela_targets(self):
        profile=json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text())
        plan,payload=prepare_preload(inspect_elf64(KERNEL),KERNEL.read_bytes(),profile,
                                    (ROOT/'evidence/globe700-preload/ram-memory-tree.txt').read_text())
        self.assertEqual(plan['module_va'],0xffffffff84755000)
        self.assertEqual(plan['stack_bytes'],16384);self.assertEqual(plan['dpcpu_allocation_bytes'],16384)
        self.assertFalse(plan['original_pt_load_extended']);self.assertFalse(plan['external_suffix_mapped'])
        records,_=parse_preload(payload,0,len(payload));tags={r['tag']:r['payload'] for r in records}
        self.assertEqual(struct.unpack('<Q',tags[3])[0],0x10000000)
        self.assertEqual(struct.unpack('<Q',tags[0x8008])[0],plan['reservation_end'])
        self.assertEqual(tags[0x8002],KERNEL.read_bytes()[:64])

    def test_unresolved_relocation_reads_require_native_production(self):
        from ps5lab.globe_preload_probe import PreloadMemory
        c=inspect_elf64(KERNEL);data=KERNEL.read_bytes()
        plan,payload=prepare_preload(c,data,json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text()),
            (ROOT/'evidence/globe700-preload/ram-memory-tree.txt').read_text())
        memory=PreloadMemory(c,data,plan['words'],plan,payload)
        readonly=memory.pending[0]
        with self.assertRaises(Dependency):memory.write(readonly,bytes(8))
        at=next(a for a in memory.pending if any(s['flags']&2 and s['vaddr']<=a and a+8<=s['vaddr']+s['memsz'] for s in memory.loads))
        with self.assertRaises(Dependency):memory.read(at,8)
        memory.write(at,bytes(7))
        with self.assertRaises(Dependency):memory.read(at+7,1)
        memory.write(at+7,b'\0');self.assertEqual(memory.read(at,8),bytes(8))
        with self.assertRaises(Dependency):memory.read(plan['old_unmapped_module_va'],4)

    def test_opt_in_native_cr3_arena_is_reserved_only_in_measured_ram(self):
        profile=json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text())
        tree=(ROOT/'evidence/globe700-preload/ram-memory-tree.txt').read_text()
        c=inspect_elf64(KERNEL);data=KERNEL.read_bytes()
        old,payload=prepare_preload(c,data,profile,tree)
        plan,reserved=prepare_preload(c,data,profile,tree,reserve_native_cr3_arena=True)
        self.assertNotIn('native_cr3_arena_reservation',old)
        self.assertEqual(plan['native_cr3_arena_reservation'],CR3_ARENA_RESERVATION)
        self.assertEqual(sum(r['pages'] for r in old['efi_descriptors'] if r['type']==7)-
                         sum(r['pages'] for r in plan['efi_descriptors'] if r['type']==7),64)
        self.assertEqual(plan['mappings'],old['mappings'])
        self.assertEqual(validate_native_cr3_reservation(plan,reserved)['wire_entry']['type'],0)
        with self.assertRaises(ValueError):validate_native_cr3_reservation(plan,payload)

    def test_native_cr3_reservation_rejects_unbacked_or_io_pool(self):
        import copy
        profile=json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text())
        tree=(ROOT/'evidence/globe700-preload/ram-memory-tree.txt').read_text()
        c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();bad=copy.deepcopy(profile)
        for row in bad['e820']:
            if row['base']<=0x260000<row['end']:row['type']=2
        with self.assertRaisesRegex(ValueError,'measured usable RAM'):
            prepare_preload(c,data,bad,tree,reserve_native_cr3_arena=True)
        with self.assertRaisesRegex(ValueError,'pc.ram'):
            prepare_preload(c,data,profile,tree.replace('pc.ram','other.ram'),reserve_native_cr3_arena=True)


class ExtendedEffectsTests(unittest.TestCase):
    def test_cdqe_sar_and_signed_division(self):
        s=state(rax=0xffffffff)
        self.assertEqual(predict(decode('4898'),s,lambda a,n:bytes(n))['after']['rax'],(1<<64)-1)
        self.assertEqual(predict(decode('c1f81f'),s,lambda a,n:bytes(n))['after']['rax'],0xffffffff)
        p=predict(decode('f7f9'),state(rax=0xfffffff9,rdx=0xffffffff,rcx=3),lambda a,n:bytes(n))
        self.assertEqual(p['after']['rax'],0xfffffffe);self.assertEqual(p['after']['rdx'],0xffffffff)
        with self.assertRaises(Dependency):predict(decode('f7f9'),state(),lambda a,n:bytes(n))

    def test_cmpxchg_checks_both_success_and_failure(self):
        i=decode('f0480fb133');read=lambda a,n:(7).to_bytes(n,'little')
        p=predict(i,state(rax=7,rbx=0x8000,rsi=9),read)
        self.assertEqual(p['writes'][0]['bytes_hex'],'0900000000000000');self.assertTrue(p['after']['eflags']&64)
        p=predict(i,state(rax=8,rbx=0x8000,rsi=9),read)
        self.assertEqual(p['after']['rax'],7);self.assertEqual(p['writes'][0]['bytes_hex'],'0700000000000000')
        self.assertFalse(p['after']['eflags']&64)

    def test_bextr_defines_cf_of_zf_and_ignores_undefined_flags(self):
        i=decode('c4e260f7c0');s=state(rax=0xf0,rbx=0x0404)
        p=predict(i,s,lambda a,n:bytes(n));self.assertEqual(p['after']['rax'],15)
        after=dict(p['after'],eflags=p['after']['eflags']^0x94)
        self.assertTrue(verify(i,s,after,lambda a,n:bytes(n),[]))
        after['eflags']^=1
        with self.assertRaises(ValueError):verify(i,s,after,lambda a,n:bytes(n),[])

    def test_native_segment_and_far_return_descriptor_effects(self):
        data=0x00cf92000000ffff;code=0x00af9a000000ffff
        system=dict(gdt_base=0x9000,gdt_limit=47)
        def read(at,n):
            if at==0x9028:return data.to_bytes(n,'little')
            if at==0x9020:return code.to_bytes(n,'little')
            if at==0x71000:return (0x123456).to_bytes(n,'little')
            if at==0x71008:return (0x20).to_bytes(n,'little')
            raise AssertionError(at)
        p=predict(decode('8ed8'),state(rax=0x28),read,system_state=system)
        self.assertEqual(p['after']['ds'],0x28)
        self.assertEqual(int.from_bytes(bytes.fromhex(p['writes'][0]['bytes_hex']),'little'),data|(1<<40))
        p=predict(decode('48cb'),state(cs=8,ss=0x28),read,system_state=system)
        self.assertEqual(p['after']['cs'],0x20);self.assertEqual(p['after']['rsp'],0x71010)
        self.assertEqual(p['after']['rip'],0x123456)

    def test_cpuid_uses_measured_profile_and_runtime_osxsave(self):
        system=dict(_cpuid={(1,0):(1,2,1<<26,4)},_cpuid_cr4=32,_cpuid_ignore_subleaf={1})
        p=predict(decode('0fa2'),state(rax=1,rcx=123,cr4=32|(1<<18)),lambda a,n:bytes(n),system_state=system)
        self.assertEqual(p['after']['rcx'],(1<<26)|(1<<27));self.assertEqual(p['after']['rbx'],2)
        with self.assertRaises(Dependency):predict(decode('0fa2'),state(rax=7),lambda a,n:bytes(n),system_state=system)

    def test_rep_copy_and_full_native_stack_clear_are_single_instructions(self):
        s=state(rcx=3,rsi=0x8000,rdi=0x9000)
        raw=b'ABCDEFGHIJKLMNOPQRSTUVWX'
        p=predict(decode('f348a5'),s,lambda a,n:raw[:n])
        self.assertEqual(p['writes'][0]['bytes_hex'],raw.hex());self.assertEqual(p['after']['rsi'],0x8018)
        self.assertEqual(p['after']['rcx'],0);self.assertEqual(p['after']['rip'],0x1003)
        p=predict(decode('f348ab'),state(rcx=2048,rdi=0x100000),lambda a,n:bytes(n))
        self.assertEqual(len(bytes.fromhex(p['writes'][0]['bytes_hex'])),16384)
        self.assertEqual(p['after']['rcx'],0)


if __name__=='__main__':unittest.main()
