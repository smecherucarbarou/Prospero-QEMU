"""Ownership, REP architecture and real captured pmap progress regressions."""
import copy
import gzip
import json
from pathlib import Path
import tempfile
import unittest
from types import SimpleNamespace

from ps5lab.globe_entry_probe import make_tables,TABLES,KERNEL,EXPECTED
from ps5lab.harness import sha256
from ps5lab.pmap_lab import rep_interval,prepare_pmap,TARGET,TARGET_BYTES,PmapMemory,native_msgbuf_spec
from ps5lab.paging_harness import diagnose,PAGE
from ps5lab.mpbs_lab import STATE
from ps5lab.x86_effects import predict,Dependency
from test_globe_handoff import decode,state
from ps5lab.pmap_batch import expected_segment,difference,calibration_reference,model_native_scan,SCAN_START

ROOT=Path(__file__).resolve().parents[1]


class PmapMappingTests(unittest.TestCase):
    def test_native_bios_alias_uses_existing_translation_and_readonly_shared_backing(self):
        from test_native_cr3_lab import fixture
        from ps5lab.pmap_lab import native_bios_spec,install_bios_alias
        layout,_,controls=fixture();va=0xffffffff88c14000
        layout.map(va,0,writable=True,executable=False);layout.map(va+0x4000,0,writable=True,executable=False)
        layout.map(va+0x8000,0,writable=True,executable=False)
        memory=PmapMemory.__new__(PmapMemory);memory.firmware_aliases=[];memory.titania_compat=False
        rows=layout.regions_after();memory.pmap_regions=[dict(pa=p,size=len(b),va=None,name=f'table-{p:x}') for p,b in rows]
        memory.buffers=[bytearray(b) for p,b in rows]
        with tempfile.TemporaryDirectory() as directory:
            profile=Path(directory)/'ram-memory-tree.txt'
            profile.write_text('FlatView #0\n AS "memory", root: system\n 0000000000000000-00000000000fffff (prio 0, ram): pc.ram\n')
            memory.plan=dict(native_bios_reads=True,ram_profile_directory=directory,
                physical_reservations=[dict(start=0,end=0x100000,role='BIOS, Multiboot, low scalar page and laboratory stack')])
            call=dict(rip=0xffffffff80a87bbb,mnemonic='call',before=dict(rdi=0x40e,rsi=2),after=dict(rip=0xffffffff80b81a00))
            returned=dict(controls,cs=0x20,rip=0xffffffff80a87bc0,rax=va+0x40e)
            spec=native_bios_spec(memory,call,returned,[]);raw=b'\x45\x23';install_bios_alias(memory,spec,raw)
            self.assertEqual(memory.read(va+0x40e,2),raw)
            with self.assertRaises(Dependency):memory.write(va+0x40e,b'\0\0')
            with self.assertRaises(Dependency):memory.fill(va+0x40e,2,b'\0')
            count=len(memory.pmap_regions)
            second=native_bios_spec(memory,call,dict(returned,rax=va+0x440e),[dict(region=spec['region'],rsp_prefix_hex=raw.hex())])
            install_bios_alias(memory,second,raw)
            self.assertEqual(len(memory.pmap_regions),count);self.assertEqual(memory.read(va+0x440e,2),raw)
            memory.active_cr3=True;memory.native_access_state=returned
            self.assertEqual(memory.read(va+0x40e,2),raw)
            self.assertEqual(memory.read(va+0x840e,2),raw)
            self.assertIsNone(memory.reconcile_table_alias(va+0x840e,raw))
            with self.assertRaises(Dependency):memory.write(va+0x840e,b'\0\0')
            from ps5lab.native_cr3_lab import physical_regions
            walk=diagnose(physical_regions(memory),returned,40,va+0x40e,2)['parts'][0]['walk']
            leaf=walk['steps'][-1]['entry_physical']
            owner=next(r for r in memory.pmap_regions if r['pa']<=leaf and leaf+8<=r['pa']+r['size'])
            owner['va']=owner['pa']
            memory.write(leaf,bytes(8))
            self.assertIsNone(memory.region(va+0x40e,2))
            self.assertEqual(memory.read(va+0x440e,2),raw)
            with self.assertRaisesRegex(ValueError,'translation differs'):
                native_bios_spec(memory,call,dict(returned,rax=va+0x40f),[])
            bad=copy.deepcopy(call);bad['before']['rdi']=0x410
            with self.assertRaisesRegex(ValueError,'request differs'):native_bios_spec(memory,bad,returned,[])
            memory.plan['native_bios_reads']=False
            with self.assertRaisesRegex(ValueError,'disabled'):native_bios_spec(memory,call,returned,[])

    def test_native_msgbuf_requires_actual_carve_ram_and_disjoint_ownership(self):
        pa=0x42dbe8000;size=0x18000;base=0xffffafe100000000;va=base+pa;slot=0xffffffff84480828
        carve=dict(rip=0xffffffff80bcaaad,retired=True,before=dict(rax=pa,rsi=slot),
                   writes_before=[dict(bytes_hex=(pa+size).to_bytes(8,'little').hex())],
                   writes_after=[dict(address=slot,bytes_hex=pa.to_bytes(8,'little').hex())])
        pointer=dict(rip=0xffffffff80bcaad8,retired=True,before=dict(rsi=va),after=STATE,
                     writes_after=[dict(address=0xffffffff844806d0,bytes_hex=va.to_bytes(8,'little').hex())])
        memory=SimpleNamespace(plan=dict(native_msgbuf_owner=True,physical_reservations=[]),
            read=lambda at,n:size.to_bytes(n,'little'),
            pmap_regions=[dict(va=base+0x100000,pa=0x100000,size=4096,owner='observed-native-pmap-allocation')])
        app=dict(backed=True,address=pa,length=size)
        with self.assertRaisesRegex(ValueError,'usable RAM'):native_msgbuf_spec(memory,[carve,pointer],dict(e820=[]),app)
        ram=dict(e820=[dict(type=1,base=0x100000000,end=0x440000000)])
        with self.assertRaisesRegex(ValueError,'overlaps'):native_msgbuf_spec(memory,[carve,pointer],ram,app)
        bad=copy.deepcopy(carve);bad['writes_after'][0]['bytes_hex']='00'*8
        with self.assertRaisesRegex(ValueError,'free interval'):native_msgbuf_spec(memory,[bad,pointer],ram,app)
        memory.plan['native_msgbuf_owner']=False
        with self.assertRaisesRegex(ValueError,'not enabled'):native_msgbuf_spec(memory,[carve,pointer],ram,app)

    def test_mp4_latches_admit_only_written_words_at_exact_offsets(self):
        memory=PmapMemory.__new__(PmapMemory);memory.plan=dict(mp4_assist_mmio=True);memory.mp4_words={}
        base=0xffffafe1e04f6000
        for off in (0,0x1000,0x2000,0x3000):
            with self.assertRaises(Dependency):memory.read(base+off,4)
            raw=(0x20020000+off).to_bytes(4,'little');memory.write(base+off,raw)
            self.assertEqual(memory.read(base+off,4),raw)
        for off,size in ((1,4),(0,8),(0x4000,4),(0,1)):
            self.assertIsNone(memory.mp4_offset(base+off,size))
        memory.plan['mp4_assist_mmio']=False;self.assertIsNone(memory.mp4_offset(base,4))

    def test_native_scan_batch_is_opt_in_and_rejects_interrupts_and_ram_test(self):
        memory=SimpleNamespace(plan={})
        before=dict(rip=SCAN_START,eflags=2,r15=0x4000,r13=0x10000,rbp=0x80000)
        self.assertIsNone(model_native_scan(memory,before,{}))
        memory.plan=dict(native_init_scan_batch=True,sony_tmr_hle_continue=True,experimental_large_ram=True)
        self.assertIsNone(model_native_scan(memory,dict(before,eflags=0x202),{}))
        self.assertIsNone(model_native_scan(memory,dict(before,r15=0x4001),{}))
        memory.read=lambda at,size:(1).to_bytes(size,'little')
        self.assertIsNone(model_native_scan(memory,before,{}))

    def test_recursive_alias_requires_native_self_reference_and_owned_backing(self):
        memory=PmapMemory.__new__(PmapMemory)
        memory.plan=dict(experimental_large_ram=True,sony_tmr_hle_continue=True)
        memory.titania_compat=False;memory.active_cr3=True
        root=0x100000;slot=309;va=(0xffff<<48)|(slot<<39)|(slot<<30)|(slot<<21)|(slot<<12)
        memory.native_access_state=dict(STATE,cr3=root)
        memory.pmap_regions=[dict(va=0xffffafe100100000,pa=root,size=4096,owner='observed-native-pmap-allocation')]
        memory.buffers=[bytearray(4096)]
        memory.buffers[0][slot*8:slot*8+8]=(root|3).to_bytes(8,'little')
        self.assertEqual(memory.read(va+slot*8,8),(root|3).to_bytes(8,'little'))
        memory.write(va+8,b'ABCDEFGH')
        self.assertEqual(memory.buffers[0][8:16],b'ABCDEFGH')
        self.assertIsNone(memory.region(va+4092,8))
        memory.buffers[0][slot*8:slot*8+8]=(0x900000|3).to_bytes(8,'little')
        self.assertIsNone(memory.region(va,8))
        memory.plan['sony_tmr_hle_continue']=False
        self.assertIsNone(memory.region(va,8))

    def test_titania_tx_is_write_only_and_does_not_alias_config(self):
        memory=PmapMemory.__new__(PmapMemory)
        memory.titania_compat=True;memory.titania_config=0xffffffff;memory.titania_tx=[]
        tx=0xffffafe1c1010104
        with self.assertRaises(Dependency):memory.check(tx,4)
        with self.assertRaises(Dependency):memory.read(tx,4)
        memory.write(tx,(0x12340041).to_bytes(4,'little'))
        self.assertEqual(memory.titania_tx,[0x41])
        self.assertEqual(memory.read(tx+4,4),bytes.fromhex('ffffffff'))
        with self.assertRaises(Dependency):memory.write(tx+8,bytes(4))

    def test_owned_native_dmap_alias_shares_backing_and_only_reconciles_authorized_ad(self):
        memory=PmapMemory.__new__(PmapMemory)
        base=0xffffafe100000000
        memory.plan=dict(experimental_large_ram=True,sony_tmr_hle_continue=True)
        memory.titania_compat=False
        memory.pmap_regions=[dict(va=0x100000,pa=0x100000,size=4096,owner='observed-native-pmap-allocation'),dict(va=base+0x200000,pa=0x200000,size=4096,owner='observed-native-pmap-allocation')]
        memory.buffers=[bytearray(4096),bytearray(4096)]
        memory.buffers[0][:8]=(0x12345003).to_bytes(8,'little')
        memory.cr3_access_entries={0x100000:0x20}
        alias=base+0x100000
        memory.reconcile_table_alias(alias,(0x12345023).to_bytes(8,'little'))
        self.assertEqual(memory.read(alias,8),memory.read(0x100000,8))
        memory.write(alias+8,b'ABCDEFGH')
        self.assertEqual(memory.read(0x100008,8),b'ABCDEFGH')
        with self.assertRaises(ValueError):memory.reconcile_table_alias(alias,(0x12346023).to_bytes(8,'little'))
        self.assertIsNone(memory.region(base+0x300000,8))

    def setUp(self):
        tables,mapping=make_tables(dict(segments=[]),512)
        self.plan=dict(ram_bytes=512<<20,physical_reservations=[dict(start=0,end=0x100000,role='BIOS'),
            dict(start=0x100000,end=0x101000,role='loader'),dict(start=TABLES,end=TABLES+0x40000,role='tables'),
            dict(start=0x10000000,end=TARGET,role='original and preload')])
        self.prepared=(None,None,tables,mapping,dict(plan=self.plan),None,None)
        self.ram=dict(e820=[dict(base=0x100000,end=512<<20,type=1)])
        self.cfg=dict(enabled=True,classification='synthetic-laboratory-only',regions=[dict(va=TARGET,pa=TARGET,size=PAGE,
            role='observed pool',owner='observed-native-pmap-allocation',initial_byte=0xa7)])

    def build(self,cfg=None):
        return prepare_pmap(self.prepared,self.cfg if cfg is None else cfg,self.ram,Path('unused'),emit=False)

    def test_opt_in_identity_preserves_original_plan_and_tables(self):
        for cfg in (None,{},dict(enabled=False)):
            got,proof=self.build(cfg if cfg is not None else {})
            self.assertIs(got,self.prepared);self.assertIsNone(proof)
        before=copy.deepcopy(self.prepared[4]);got,proof=self.build()
        self.assertEqual(self.prepared[4],before);self.assertEqual(got[4]['plan']['physical_reservations'],self.plan['physical_reservations'])
        self.assertFalse(proof['efi_changed']);self.assertFalse(proof['hardware_authenticated'])

    def test_owned_first_page_ends_at_next_fault_and_is_nx_supervisor(self):
        got,_=self.build();tables=got[2]
        walk=diagnose([(TABLES,tables)],STATE,40,TARGET,8,access='write')['parts'][0]['walk']
        self.assertTrue(walk['access_allowed']);self.assertEqual(walk['physical_address'],TARGET)
        self.assertTrue(walk['effective_nx']);self.assertFalse(walk['effective_user'])
        missing=diagnose([(TABLES,tables)],STATE,40,TARGET+PAGE,8,access='write')['parts'][0]['walk']
        self.assertEqual((missing['exception'],missing['error_code']),(14,2))

    def test_separate_physical_backing_keeps_same_linear_address(self):
        self.cfg['regions'][0]['pa']=0x18000000;got,_=self.build()
        walk=diagnose([(TABLES,got[2])],STATE,40,TARGET,8)['parts'][0]['walk']
        self.assertEqual(walk['physical_address'],0x18000000)

    def test_ownership_rejects_kernel_preload_stack_tables_and_ram_end(self):
        for pa in (0x70000,0x100000,TABLES,0x14400000,0x20000000):
            cfg=copy.deepcopy(self.cfg);cfg['regions'][0]['pa']=pa
            with self.subTest(pa=pa),self.assertRaises(ValueError):self.build(cfg)

    def test_usable_ram_hole_rejected(self):
        self.ram['e820'][0]['end']=TARGET
        with self.assertRaises(ValueError):self.build()

    def test_virtual_collision_and_unaligned_span_rejected(self):
        for va,size in ((0x70000,PAGE),(TARGET+1,PAGE),(TARGET,PAGE-1)):
            cfg=copy.deepcopy(self.cfg);cfg['regions'][0].update(va=va,size=size)
            with self.subTest(va=va,size=size),self.assertRaises(ValueError):self.build(cfg)

    def test_backing_owner_and_classification_required(self):
        for key,value in [('classification','authentic'),('owner','unclaimed')]:
            cfg=copy.deepcopy(self.cfg)
            if key=='owner':cfg['regions'][0][key]=value
            else:cfg[key]=value
            with self.assertRaises(ValueError):self.build(cfg)

    def test_cr3_changes_translation_not_just_mapping_metadata(self):
        got,_=self.build();new_state=dict(STATE,cr3=TABLES+0x1000)
        different=diagnose([(TABLES,got[2])],new_state,40,TARGET,8)
        self.assertFalse(different['allowed'])

    def test_extended_page_table_arena_is_an_exclusive_ram_owner(self):
        self.cfg['table_arena_bytes']=0x60000
        got,proof=self.build();self.assertEqual(proof['table_arena_extension']['start'],0x240000)
        self.cfg['regions'][0]['pa']=0x250000
        with self.assertRaises(ValueError):self.build()


class RepSemanticsTests(unittest.TestCase):
    def test_native_cr3_remains_gated_in_reference_effect_checker(self):
        with self.assertRaisesRegex(Dependency,'new-page-table-root-contract'):
            predict(decode('0f22da'),state(rdx=0x14575000),lambda a,n:b'')

    def test_batch_snapshot_includes_original_bss_and_observed_native_changes(self):
        memory=SimpleNamespace(data=b'ab',changed={0x1003:7})
        segment=dict(link_vaddr=0x1000,memory_bytes=4,file_bytes=2,source_offset=0)
        self.assertEqual(expected_segment(segment,memory),b'ab\x00\x07')
        old=bytes(9000);new=b'X'*8700+bytes(300)
        rebuilt=bytearray(old)
        for edit in difference(0x1000,old,new):
            at=edit['address']-0x1000;raw=bytes.fromhex(edit['bytes_hex']);rebuilt[at:at+len(raw)]=raw
        self.assertEqual(bytes(rebuilt),new)

    def test_icount_metadata_calibration_matches_independent_rsp_loop(self):
        proof=calibration_reference()
        self.assertEqual(proof['count'],41200)
        self.assertEqual(proof['before']['rip'],0xffffffff80aa37a0)
        self.assertEqual(proof['after']['rip'],0xffffffff80aa37b2)
        self.assertEqual(proof['after']['rcx'],0)
    def test_imul_signed_products_and_defined_overflow_flags(self):
        for a,b,expected,overflow in [(5,7,35,False),(-5,7,-35,False),(0x7fffffff,2,0xfffffffe,True),(-0x80000000,-1,0x80000000,True)]:
            e=predict(decode('0fafc1'),state(rax=a&0xffffffff,rcx=b&0xffffffff,eflags=0x843),lambda a,n:b'')
            self.assertEqual(e['after']['rax'],expected&0xffffffff)
            self.assertEqual(e['after']['eflags']&0x801,0x801 if overflow else 0)
            self.assertEqual(e['flags_mask']&0xd4,0)
        e=predict(decode('486bd068'),state(rax=(1<<64)-1),lambda a,n:b'')
        self.assertEqual(e['after']['rdx'],(1<<64)-104)

    def test_exact_original_qword_interval(self):
        got=rep_interval(dict(rdi=TARGET,rcx=0x406200,eflags=6))
        self.assertEqual((got['start'],got['end'],got['bytes'],got['pages']),(TARGET,0x16581000,TARGET_BYTES,0x2031))

    def test_direction_flag_reverses_store_addresses(self):
        got=rep_interval(dict(rdi=0x2010,rcx=4,eflags=0x402))
        self.assertEqual((got['start'],got['end'],got['next_rdi']),(0x1ff8,0x2018,0x1ff0))
        self.assertEqual((got['pages'],got['df']),(2,1))

    def test_partial_page_progress_does_not_complete_rep(self):
        got=rep_interval(dict(rdi=TARGET,rcx=0x406200,eflags=6),count=512)
        self.assertEqual((got['bytes'],got['next_rdi']),(PAGE,TARGET+PAGE))
        self.assertEqual(0x406200-got['count'],0x406000)

    def test_zero_count_has_no_memory_access_even_noncanonical_destination(self):
        got=rep_interval(dict(rdi=0x800000000000,rcx=0,eflags=0x402))
        self.assertEqual((got['bytes'],got['pages'],got['next_rdi']),(0,0,0x800000000000))

    def test_invalid_counts_address_wrap_and_canonical_hole_rejected(self):
        for s in [dict(rdi=0,rcx=2,eflags=0x402),dict(rdi=(1<<64)-4,rcx=1,eflags=2),dict(rdi=0x7ffffffffffc,rcx=2,eflags=2)]:
            with self.assertRaises(ValueError):rep_interval(s)
        with self.assertRaises(ValueError):rep_interval(dict(rdi=0x1000,rcx=1,eflags=2),count=2)

    def test_actual_partial_rep_capture_has_512_stores_and_native_pf(self):
        p=ROOT/'evidence/pmap-runtime-lab/first/A-minimal-identity/report.json.gz'
        r=json.loads(gzip.decompress(p.read_bytes()));e=r['pmap_rep_events'][0]
        self.assertEqual(e['rep_iterations'],512);self.assertFalse(e['retired'])
        self.assertEqual(e['after']['rdi'],TARGET+PAGE);self.assertEqual(e['after']['rcx'],0x406000)
        self.assertEqual(e['after']['cr2'],TARGET+PAGE);self.assertEqual(e['fault']['error_code'],2)

    def test_sony_msr_strict_oracle_and_original_elf_remain_intact(self):
        with self.assertRaises(Dependency):predict(decode('0f30'),state(rcx=0xc000010f,rax=1),lambda a,n:b'')
        self.assertEqual(sha256(KERNEL),EXPECTED)
