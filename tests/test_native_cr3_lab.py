"""CR3 extension conflicts, ownership, permissions and captured native execution."""
import copy
import gzip
import json
from pathlib import Path
import struct
import unittest
from types import SimpleNamespace

from ps5lab.early_paging import PhysicalCapture,NX
from ps5lab.paging_harness import NativePagingExtension,diagnose,PAGE
from ps5lab.native_cr3_lab import backing,reconcile_ad,NEXT_RIP,tmr_code_pages,TMR_CONTINUATION,loader_allocation_pages
from ps5lab.globe_entry_probe import TABLES,KERNEL,EXPECTED,make_tables
from ps5lab.harness import sha256
from ps5lab.x86_effects import predict,Dependency
from test_globe_handoff import decode,state
import test_pmap_lab as existing

ROOT=Path(__file__).resolve().parents[1]


def fixture():
    base=0x400000;raw=bytearray(3*PAGE);arena=dict(pa=0x800000,size=4*PAGE)
    va=0xffffffff80aa4000
    struct.pack_into('<Q',raw,511*8,base+PAGE|3)
    struct.pack_into('<Q',raw,PAGE+510*8,base+2*PAGE|3)
    regions=[(base,raw),(arena['pa'],bytes(arena['size']))]
    owners=[dict(pa=base,size=len(raw)),arena]
    controls=dict(cr0=0x80010033,cr3=base,cr4=0x20,efer=0xd00)
    return NativePagingExtension(regions,owners,controls,arena),va,controls


class NativeCr3Tests(unittest.TestCase):
    def test_loader_stack_continuity_requires_existing_owned_writable_nx_backing(self):
        from ps5lab.globe_preload import map_ranges
        va=0xffffffff84756000;pa=0x14546000
        regions=[dict(va=va,pa=pa,size=PAGE,role='Stack bytes requested by original kernel constant'),
                 dict(va=va+PAGE,pa=pa+PAGE,size=PAGE,role='DPCPU allocation derived from native template extent and 16 KiB rounding')]
        tables,mapping=make_tables(dict(segments=[dict(index=1,link_vaddr=0xffffffff80210000,
            staging_physical=0x10000000,memory_bytes=PAGE,permissions='R-X')]),512)
        tables,_=map_ranges(tables,mapping,regions)
        plan=dict(native_loader_allocation_continuity=True,sony_tmr_hle_continue=True,native_xstate_receipts=True,
            stack_va=va,stack_bytes=PAGE,dpcpu_allocation_bytes=PAGE,mappings=regions,
            physical_reservations=[dict(start=pa,end=pa+3*PAGE,
                role='Explicit environment, preload, native stack and DPCPU allocation')])
        memory=SimpleNamespace(plan=plan,read=lambda a,n:b'\x5a'*n)
        controls=dict(cr0=0x80010033,cr3=TABLES,cr4=0x20,efer=0xd00)
        pages=list(loader_allocation_pages(memory,tables,controls))
        self.assertEqual([(p['va'],p['pa'],p['writable'],p['executable']) for p in pages],
                         [(va,pa,True,False),(va+PAGE,pa+PAGE,True,False)])
        plan['native_loader_allocation_continuity']=False
        self.assertEqual(list(loader_allocation_pages(memory,tables,controls)),[])
        plan['native_loader_allocation_continuity']=True
        regions[0]['pa']+=PAGE
        with self.assertRaisesRegex(ValueError,'translation/backing/permissions'):
            list(loader_allocation_pages(memory,tables,controls))
        regions[0]['pa']-=PAGE
        plan['physical_reservations']=[]
        with self.assertRaisesRegex(ValueError,'not reserved'):
            list(loader_allocation_pages(memory,tables,controls))

    def test_native_scratch_cleanup_reload_requires_same_root_cpl0_and_no_pcid(self):
        rip=0xffffffff80bca7dd;i=decode('0f22d8',rip)
        before=state(rip=rip,rax=0x14564000,cr3=0x14564000,cs=0x20)
        system=dict(_sony_tmr_hle_continue=True)
        effect=predict(i,before,lambda a,n:bytes(n),system_state=system)
        self.assertEqual(effect['after'],dict(before,rip=rip+3))
        for registers,context in ((before,{}),(dict(before,rax=0x14565000),system),
                                  (dict(before,cr4=before['cr4']|(1<<17)),system),(dict(before,cs=3),system)):
            with self.assertRaises(Dependency):predict(i,registers,lambda a,n:bytes(n),system_state=context)

    def test_pte_container_preserves_absent_leaf_and_existing_entries(self):
        layout,va,s=fixture();table=layout.ensure_leaf_table(va)
        w=diagnose(layout.regions_after(),s,40,va,1)['parts'][0]['walk']
        self.assertEqual(w['missing_entry']['shift'],12)
        self.assertEqual(w['missing_entry']['table_physical'],table)
        self.assertEqual(bytes(layout.page(table)),bytes(PAGE))
        edits=layout.edits();self.assertEqual(len(edits),1)
        self.assertEqual(layout.ensure_leaf_table(va),table);self.assertEqual(layout.edits(),edits)
        layout.map(va,0x12345000,executable=True);after=layout.edits()
        self.assertEqual(layout.ensure_leaf_table(va),table);self.assertEqual(layout.edits(),after)

    def test_disabled_profile_adds_no_arena_or_runtime_hook(self):
        f=existing.PmapMappingTests();f.setUp()
        cfg=copy.deepcopy(f.cfg);cfg['native_cr3_kernel_map_lab']=dict(enabled=False,mode='continuity')
        prepared,proof=f.build(cfg)
        self.assertNotIn('cr3_table_arena',prepared[4]['plan'])
        self.assertNotIn('native_cr3_kernel_map_lab',prepared[4]['plan'])
        self.assertEqual(len(proof['regions']),1)

    def test_profile_arena_must_be_unowned_usable_ram(self):
        f=existing.PmapMappingTests();f.setUp()
        f.cfg['native_cr3_kernel_map_lab']=dict(enabled=True,mode='instruction-page')
        f.plan['physical_reservations'].append(dict(start=0x260000,end=0x261000,role='conflict'))
        with self.assertRaises(ValueError):f.build()

    def test_disabled_native_fetch_is_not_present_pf16(self):
        layout,va,s=fixture();w=diagnose(layout.regions,s,40,va,1,access='execute')['parts'][0]['walk']
        self.assertEqual((w['exception'],w['error_code'],w['missing_entry']['index']),(14,16,5))

    def test_minimal_map_has_actual_pa_supervisor_ro_executable_4k(self):
        layout,va,s=fixture();layout.map(va,0x12345000,executable=True)
        result=diagnose(layout.regions_after(),s,40,va+0x4af,6,access='execute')
        w=result['parts'][0]['walk']
        self.assertTrue(result['allowed'])
        self.assertEqual((w['physical_address'],w['page_size'],w['effective_user'],w['effective_writable'],w['effective_nx']),
                         (0x123454af,PAGE,False,False,False))
        self.assertEqual(len(layout.edits()),2)
        self.assertTrue(all(e['before_hex']=='00'*8 for e in layout.edits()))

    def test_unrelated_native_entries_and_original_capture_preserved(self):
        layout,va,s=fixture();before=bytes(layout.regions[0][1])
        layout.map(va,0x12345000,executable=True)
        self.assertEqual(layout.regions[0][1],before)
        self.assertEqual(layout.pages[0x400000],before[:PAGE])
        self.assertEqual(layout.pages[0x401000],before[PAGE:2*PAGE])
        self.assertFalse(diagnose(layout.regions_after(),s,40,va+PAGE,1)['allowed'])

    def test_overlay_views_cannot_modify_original_backing(self):
        layout,va,state=fixture()
        original=bytes(layout.regions[0][1])
        layout.map(va,0x12345000,executable=True)
        views=[raw for _,raw in layout.regions_after() if isinstance(raw,memoryview)]
        self.assertTrue(views)
        for raw in views:
            self.assertTrue(raw.readonly)
            with self.assertRaises(TypeError):raw[0]=0xff
        self.assertEqual(bytes(layout.regions[0][1]),original)
        self.assertTrue(diagnose(layout.regions_after(),state,40,va,1,access='execute')['allowed'])

    def test_valid_mapping_cannot_be_replaced_or_permissions_changed(self):
        layout,va,s=fixture();layout.map(va,0x12345000,executable=True);before=layout.edits()
        layout.map(va,0x12345000,executable=True);self.assertEqual(layout.edits(),before)
        for kw in (dict(pa=0x12346000,executable=True),dict(pa=0x12345000,executable=False),
                   dict(pa=0x12345000,executable=True,writable=True)):
            with self.subTest(kw=kw),self.assertRaisesRegex(ValueError,'conflicts'):layout.map(va,**kw)

    def test_nonpresent_nonzero_native_entry_cannot_be_overwritten(self):
        layout,va,s=fixture();struct.pack_into('<Q',layout.regions[0][1],2*PAGE+5*8,0x800)
        with self.assertRaisesRegex(ValueError,'Conflicting'):layout.map(va,0x100000,executable=True)

    def test_unowned_table_pointer_rejected(self):
        layout,va,s=fixture();struct.pack_into('<Q',layout.regions[0][1],PAGE+510*8,0x900003)
        with self.assertRaisesRegex(ValueError,'outside explicitly owned'):layout.map(va,0x100000,executable=True)

    def test_nonzero_private_arena_rejected(self):
        layout,va,s=fixture();regions=[layout.regions[0],(0x800000,b'X'+bytes(4*PAGE-1))]
        with self.assertRaisesRegex(ValueError,'not zero'):NativePagingExtension(regions,layout.owners,s,layout.arena)

    def test_smap_supervisor_only_audit_preserves_controls_and_refuses_user(self):
        layout,va,s=fixture();layout.map(va,0x12345000,executable=True);s=dict(s,cr4=s['cr4']|(1<<20)|(1<<21))
        before=dict(s)
        self.assertTrue(diagnose(layout.regions_after(),s,40,va,1,access='execute',supervisor_only=True)['allowed'])
        self.assertEqual(s,before)
        with self.assertRaises(ValueError):diagnose(layout.regions_after(),s,40,va,1,access='execute')
        for raw in layout.pages.values():
            for off in range(0,PAGE,8):
                value=struct.unpack_from('<Q',raw,off)[0]
                if value&1:struct.pack_into('<Q',raw,off,value|4)
        with self.assertRaisesRegex(ValueError,'user translation'):
            diagnose(layout.regions_after(),s,40,va,1,supervisor_only=True)

    def test_ad_reconciliation_only_admits_retired_access_entries(self):
        region=dict(pa=0x1000,size=PAGE);raw=bytearray(PAGE);struct.pack_into('<Q',raw,0,0x2003)
        memory=SimpleNamespace(buffers=[raw],pmap_regions=[region],cr3_access_entries={0x1000:0x20})
        new=bytearray(raw);struct.pack_into('<Q',new,0,0x2023)
        self.assertEqual(len(reconcile_ad(memory,region,new)),1)
        for entry in (0x2063,0x3023,0x2003):
            bad=bytearray(new);struct.pack_into('<Q',bad,0,entry)
            with self.assertRaises(ValueError):reconcile_ad(memory,region,bad)

    def test_backing_uses_verified_segment_placement_not_virtual_bits(self):
        va=0xffffffff80210000;pa=0x10000000
        segments=[dict(index=1,link_vaddr=va,staging_physical=pa,file_bytes=PAGE,memory_bytes=PAGE,permissions='R-X')]
        tables,_=make_tables(dict(segments=segments),512)
        memory=SimpleNamespace(plan=dict(segment_mapping=dict(segments=segments)))
        got=backing(memory,tables,dict(cr0=0x80010033,cr3=TABLES,cr4=0x20,efer=0xd00),va+7,'execute')
        self.assertEqual(got['pa'],pa)
        self.assertNotEqual(got['pa'],va&0xffffffff)
        segments[0]['staging_physical']+=PAGE
        with self.assertRaisesRegex(ValueError,'disagrees'):backing(memory,tables,dict(cr0=0x80010033,cr3=TABLES,cr4=0x20,efer=0xd00),va,'execute')

    def test_tmr_continuation_uses_only_owned_original_file_pages(self):
        va=TMR_CONTINUATION[0]&-PAGE
        pa=0x10000000
        size=((TMR_CONTINUATION[1]&-PAGE)-va)+PAGE
        segment=dict(index=1,link_vaddr=va,staging_physical=pa,source_offset=0,file_bytes=size,
                     memory_bytes=size,permissions='R-X')
        tables,_=make_tables(dict(segments=[segment]),512)
        image=b'\x90'*size
        reservations=[dict(start=pa,end=pa+size,role='Original declared kernel footprint')]
        memory=SimpleNamespace(plan=dict(segment_mapping=dict(segments=[segment]),
                                         physical_reservations=reservations),data=image,
                               read=lambda address,count: image[address-va:address-va+count])
        controls=dict(cr0=0x80010033,cr3=TABLES,cr4=0x20,efer=0xd00)
        pages=list(tmr_code_pages(memory,tables,controls))
        self.assertEqual([r['target'] for r in pages],list(TMR_CONTINUATION))
        self.assertEqual([(r['pa'],r['writable'],r['executable']) for r in pages],
                         [(pa,False,True),(pa+size-PAGE,False,True)])
        reservations[0]['end']-=PAGE
        with self.assertRaisesRegex(ValueError,'outside original ELF ownership'):
            list(tmr_code_pages(memory,tables,controls))
        reservations[0]['end']+=PAGE
        memory.read=lambda address,count: bytes(count)
        with self.assertRaisesRegex(ValueError,'differs from original ELF bytes'):
            list(tmr_code_pages(memory,tables,controls))

    def test_tmr_continuation_requires_explicit_continuity_profile(self):
        f=existing.PmapMappingTests();f.setUp()
        for enabled,mode in ((False,'continuity'),(True,'instruction-page')):
            cfg=copy.deepcopy(f.cfg)
            cfg['native_cr3_kernel_map_lab']=dict(enabled=enabled,mode=mode,tmr_continuation_pages=True)
            with self.subTest(enabled=enabled,mode=mode),self.assertRaisesRegex(ValueError,'require'):
                f.build(cfg)
        reference=json.loads((ROOT/'configs/pmap-lab/native-cr3-kernel-map-continuity-lab.json').read_text())
        candidate=json.loads((ROOT/'configs/pmap-lab/native-cr3-tmr-continuation-lab.json').read_text())
        self.assertNotIn('tmr_continuation_pages',reference['native_cr3_kernel_map_lab'])
        self.assertIs(candidate['native_cr3_kernel_map_lab']['tmr_continuation_pages'],True)
        self.assertEqual(reference['regions'],candidate['regions'])

    def test_original_native_cr3_remains_gated_without_lab(self):
        with self.assertRaisesRegex(Dependency,'new-page-table-root-contract'):
            predict(decode('0f22da'),state(rdx=0x14575000),lambda a,n:b'')

    def test_fence_and_privileged_cache_instruction_register_oracles(self):
        for raw in ('0faef0','0f09'):
            before=state(cs=0x20);insn=decode(raw)
            effect=predict(insn,before,lambda a,n:b'')
            self.assertEqual(effect['after'],dict(before,rip=before['rip']+insn.size))
            self.assertEqual(effect['writes'],[])
        with self.assertRaises(Dependency):predict(decode('0f09'),state(cs=0x23),lambda a,n:b'')

    def test_original_kernel_integrity(self):self.assertEqual(sha256(KERNEL),EXPECTED)

    def test_captured_abc_execute_original_cr3_and_c_retires_next_instruction(self):
        root=ROOT/'evidence/native-cr3-kernel-map-lab'
        paths=[root/'A-reference-live/H-native-cr3-observation',root/'B-final/native-cr3-kernel-map-lab',
               root/'C-final/native-cr3-kernel-map-continuity-lab']
        reports=[]
        for p in paths:
            raw=p/'report.json.gz';reports.append(json.loads(gzip.decompress(raw.read_bytes())))
        a,b,c=reports
        self.assertFalse(a['native_cr3_transition']['required_walks']['next_code']['allowed'])
        self.assertEqual(len(b['native_cr3_kernel_map_lab']['pages']),1)
        for r in (b,c):
            switch=next(s for s in r['steps'] if s['mode']=='native-cr3-kernel-map-lab')
            self.assertEqual((switch['before']['cr3'],switch['after']['cr3'],switch['after']['rip']),(TABLES,0x14575000,NEXT_RIP))
        next_insn=next(s for s in c['steps'] if s['rip']==NEXT_RIP)
        self.assertTrue(next_insn['retired']);self.assertEqual(next_insn['after']['rip'],NEXT_RIP+6)
        self.assertEqual(c['final_registers']['rip'],0xffffffff80dc24df)
        self.assertFalse(c.get('pmap_returned',False));self.assertFalse(c['kernel_exception_vectors'])
        self.assertTrue(all(json.loads((p/'independent-verification.json').read_text())['passed'] for p in paths))

    def test_native_physical_window_mismatch_is_supported_by_saved_getter_inputs(self):
        p=ROOT/'evidence/native-cr3-kernel-map-lab/A-reference-live/H-native-cr3-observation/targeted-handoff-cause.json'
        r=json.loads(p.read_text())
        self.assertEqual((r['native_physical_range_start'],r['native_text_physical_start']),(0xfff0000,0x10000000))
        self.assertEqual((r['native_first_pd_index'],r['linked_rip_pd_index']),(127,5))
        self.assertEqual((r['native_alias_virtual'],r['native_alias_page_size']),(0xffffffff908944ac,0x200000))
