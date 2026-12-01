"""Laboratory mapping, isolation and observed-retirement negative controls."""
import copy
import inspect
import json
from pathlib import Path
import unittest

from ps5lab.globe_entry_probe import TABLES,make_tables,EXPECTED,KERNEL,walk
from ps5lab.globe_handoff_probe import run_once
from ps5lab.harness import sha256
from ps5lab.mpbs_lab import initialize,map_lab,diagnostic_bytes,FRONTIER,READ,STATE
from ps5lab.paging_harness import PAGE,diagnose
from ps5lab.x86_effects import predict,verify,Dependency,arithmetic
from ps5lab.mpbs_trace import compare_prefix_trace
from test_globe_handoff import decode,state

ROOT=Path(__file__).resolve().parents[1]


class MpbsLabTests(unittest.TestCase):
    def setUp(self):
        self.tables,self.mapping=make_tables(dict(segments=[]),512)
        self.plan=dict(ram_bytes=512<<20,physical_reservations=[
            dict(start=0,end=0x100000,efi_type=0,role='BIOS'),
            dict(start=0x100000,end=0x101000,efi_type=2,role='loader'),
            dict(start=TABLES,end=TABLES+0x40000,efi_type=2,role='tables')])
        self.e820=[dict(base=0x100000,end=512<<20,type=1)]
        self.cfg=dict(enabled=True,classification='synthetic-laboratory-only',
                      va=READ&-PAGE,pa=0x1f000000,size=PAGE,pattern='zero',overrides=[])

    def build(self,cfg=None):
        return map_lab(self.tables,self.mapping,self.plan,self.e820,self.cfg if cfg is None else cfg)

    def test_disabled_profile_is_identity_and_normal_runner_defaults_off(self):
        for cfg in ({},dict(enabled=False)):
            tables,mapping,proof=self.build(cfg)
            self.assertIs(tables,self.tables);self.assertIs(mapping,self.mapping);self.assertIsNone(proof)
        self.assertIsNone(inspect.signature(run_once).parameters['laboratory'].default)
        self.assertFalse(walk(self.tables,READ)['present'])

    def test_requires_explicit_classification(self):
        self.cfg['classification']='authentic'
        with self.assertRaises(ValueError):self.build()

    def test_hierarchy_exact_physical_and_permissions(self):
        old=bytes(self.tables);tables,mapping,proof=self.build()
        result=diagnose([(TABLES,tables)],STATE,40,READ,8)['parts'][0]['walk']
        self.assertEqual([r['index'] for r in result['steps']],[256,0,0,155])
        self.assertEqual(result['physical_address'],self.cfg['pa']+0x6c4)
        self.assertFalse(result['effective_user']);self.assertFalse(result['effective_writable'])
        self.assertTrue(result['effective_nx']);self.assertEqual(self.tables,old)
        self.assertEqual(len(mapping),len(self.mapping)+1)

    def test_exact_page_boundaries_no_unrequested_extension(self):
        _,_,proof=self.build();b=proof['boundaries'];va=self.cfg['va']
        self.assertEqual([b[hex(a)] for a in [va-1,va,va+PAGE-1,va+PAGE]],[False,True,True,False])

    def test_readonly_nx_and_supervisor_are_enforced_by_independent_walker(self):
        tables,_,_=self.build()
        for context in (dict(access='write'),dict(access='execute'),dict(cpl=3)):
            self.assertFalse(diagnose([(TABLES,tables)],STATE,40,READ,8,**context)['allowed'])

    def test_physical_reservation_and_table_aliases_rejected(self):
        for pa in [0x70000,0x100000,TABLES,TABLES+0x3f000]:
            with self.subTest(pa=pa),self.assertRaises(ValueError):self.build(dict(self.cfg,pa=pa))

    def test_ram_holes_and_above_512m_rejected(self):
        for pa in [0x20000000,0x20001000]:
            with self.subTest(pa=pa),self.assertRaises(ValueError):self.build(dict(self.cfg,pa=pa))
        self.e820=[dict(base=0x100000,end=0x10000000,type=1)]
        with self.assertRaises(ValueError):self.build()

    def test_virtual_conflict_and_noncanonical_addresses_rejected(self):
        for va in [0x70000,0x100000,0x800000000000]:
            with self.subTest(va=va),self.assertRaises(ValueError):self.build(dict(self.cfg,va=va))

    def test_alignment_and_bounded_sizes(self):
        for kw in [dict(pa=0x1f000001),dict(va=READ),dict(size=1),dict(size=5*PAGE),dict(size=0)]:
            with self.subTest(kw=kw),self.assertRaises(ValueError):self.build(dict(self.cfg,**kw))

    def test_deterministic_patterns_and_field_overrides(self):
        cfg=dict(self.cfg,pattern='diagnostic',overrides=[dict(offset=0x6c4,bytes_hex='efcdab8967452301')])
        raw=initialize(cfg);self.assertEqual(raw[0x6c4:0x6cc].hex(),'efcdab8967452301')
        self.assertEqual(raw[:0x6c4],diagnostic_bytes(PAGE)[:0x6c4])
        self.assertEqual(raw,initialize(copy.deepcopy(cfg)))
        self.assertEqual(initialize(self.cfg),bytes(PAGE))

    def test_invalid_and_overlapping_field_overrides_rejected(self):
        for overrides in [[dict(offset=PAGE-1,bytes_hex='ffff')],[dict(offset=-1,bytes_hex='00')],
                          [dict(offset=4,bytes_hex='0000'),dict(offset=5,bytes_hex='01')]]:
            with self.subTest(overrides=overrides),self.assertRaises(ValueError):initialize(dict(self.cfg,overrides=overrides))

    def test_no_user_or_executable_synthetic_regions(self):
        for key in ['user','executable']:
            with self.assertRaises(ValueError):self.build(dict(self.cfg,**{key:True}))

    def test_sony_msr_strict_oracle_remains_isolated(self):
        for context in [None,{},dict(_sony_msr_experiment=False)]:
            with self.assertRaisesRegex(Dependency,'unmodeled-msr'):
                predict(decode('0f30'),state(rcx=0xc000010f,rax=1),lambda a,n:b'',system_state=context)

    def test_original_elf_integrity(self):
        self.assertEqual(sha256(KERNEL),EXPECTED)

    def test_captured_frontier_retirement_and_tampered_rip_negative_control(self):
        import gzip
        directory=ROOT/'evidence/mpbs-runtime-lab/matrix-03/A-diagnostic'
        raw=(directory/'report.json.gz').read_bytes()
        r=json.loads(gzip.decompress(raw));s=r['frontier_retirement']
        self.assertEqual(s['rip'],FRONTIER);self.assertEqual(s['after']['rip'],FRONTIER+3)
        self.assertEqual(s['after']['rax'],int.from_bytes(bytes.fromhex(s['reads'][0]['bytes_hex']),'little'))
        i=decode(s['bytes_hex'],FRONTIER);read=lambda at,n:bytes.fromhex(s['reads'][0]['bytes_hex'])
        verify(i,s['before'],s['after'],read,[])
        corrupt=dict(s['after'],rip=FRONTIER)
        with self.assertRaisesRegex(ValueError,'unexpected register rip'):verify(i,s['before'],corrupt,read,[])


class DownstreamX86Tests(unittest.TestCase):
    def test_rol_ax_eight_preserves_upper_bits_and_defined_flags(self):
        s=state(rax=0xfedcba9876541234,eflags=0x246)
        e=predict(decode('66c1c008'),s,lambda a,n:b'')
        self.assertEqual(e['after']['rax'],0xfedcba9876543412)
        self.assertEqual(e['after']['eflags']&~0x801,s['eflags']&~0x801)
        self.assertFalse(e['flags_mask']&0x800)

    def test_rol_one_carry_overflow_and_count_mask(self):
        e=predict(decode('66d1c0'),state(rax=0x8000),lambda a,n:b'')
        self.assertEqual(e['after']['rax'],1);self.assertEqual(e['after']['eflags']&0x801,0x801)
        e=predict(decode('66c1c020'),state(rax=0x1234,eflags=0x803),lambda a,n:b'')
        self.assertEqual(e['after']['rax'],0x1234);self.assertEqual(e['after']['eflags'],0x803)

    def test_xchg_registers_exchange_original_values_without_flags(self):
        s=state(rsi=0x1234,rdi=0xfedc,eflags=0x847)
        e=predict(decode('4887fe'),s,lambda a,n:b'')
        self.assertEqual((e['after']['rsi'],e['after']['rdi']),(0xfedc,0x1234))
        self.assertEqual(e['after']['eflags'],s['eflags'])

    def test_movbe_load_and_store_reverse_bytes_without_flags(self):
        s=state(rdx=0x100,rcx=0xaabbccdd,eflags=0x847)
        e=predict(decode('0f38f04a0c'),s,lambda a,n:bytes.fromhex('12345678'))
        self.assertEqual(e['after']['rcx'],0x12345678);self.assertEqual(e['after']['eflags'],s['eflags'])
        e=predict(decode('0f38f14a0c'),s,lambda a,n:b'')
        self.assertEqual(e['writes'],[dict(address=0x10c,bytes_hex='aabbccdd')])

    def test_rorx_32bit_zero_extension_and_flags_preserved(self):
        e=predict(decode('c4e37bf0c91f'),state(rcx=0xffff123480000001,eflags=0x847),lambda a,n:b'')
        self.assertEqual(e['after']['rcx'],3);self.assertEqual(e['after']['eflags'],0x847)

    def test_andn_flags_zero_extension_and_undefined_pf_af(self):
        e=predict(decode('c4c278f2f4'),state(rax=0xffffffff, r12=0x80000000,eflags=0x803),lambda a,n:b'')
        self.assertEqual(e['after']['rsi'],0)
        self.assertEqual(e['after']['eflags']&0x8c1,0x40)
        self.assertEqual(e['flags_mask']&0x14,0)

    def test_blsr_register_memory_widths_and_only_undefined_flags_ignored(self):
        vectors={32:[(0,0,0x41),(1,0,0x40),(0x4000,0,0x40),(0x80000000,0,0x40),
                     (0x80000001,0x80000000,0x80),(0xffffffff,0xfffffffe,0x80)],
                 64:[(0,0,0x41),(1,0,0x40),(0x4000,0,0x40),(1<<63,0,0x40),
                     ((1<<63)|1,1<<63,0x80),((1<<64)-1,(1<<64)-2,0x80)]}
        for bits,rows in vectors.items():
            for memory in (False,True):
                insn=decode(('c4e278' if bits==32 else 'c4e2f8')+'f3'+('0f' if memory else 'c8'))
                for source,result,flags in rows:
                    before=state(rax=source if bits==64 else source|0xfedcba9800000000,rdi=0x8000,eflags=0xad7)
                    raw=source.to_bytes(bits//8,'little')
                    def read(at,n):
                        self.assertEqual((at,n),(0x8000,bits//8));return raw
                    effect=predict(insn,before,read)
                    self.assertEqual(effect['after']['rax'],result)
                    self.assertEqual(effect['after']['eflags']&0x8c1,flags)
                    self.assertEqual(effect['after']['eflags']&~0x8d5,before['eflags']&~0x8d5)
                    self.assertEqual(effect['flags_mask'],~0x14)
                    self.assertEqual(effect['reads'],[dict(address=0x8000,bytes_hex=raw.hex())] if memory else [])
                    self.assertEqual(effect['writes'],[])
                    verify(insn,before,dict(effect['after'],eflags=effect['after']['eflags']^0x14),read,[])
                    with self.assertRaises(ValueError):
                        verify(insn,before,dict(effect['after'],eflags=effect['after']['eflags']^1),read,[])

    def test_adc_sbb_exhaustive_byte_carry_overflow_and_auxiliary_carry(self):
        for kind in ('adc','sbb'):
            for a in range(256):
                for b in range(256):
                    for carry in (0,1):
                        s=dict(eflags=2|carry);v,_=arithmetic(s,kind,a,b,8)
                        full=a+b+carry if kind=='adc' else a-b-carry
                        signed=(a if a<128 else a-256)+(b if b<128 else b-256)*(1 if kind=='adc' else -1)+(carry if kind=='adc' else -carry)
                        auxiliary=(a&15)+(b&15)+carry>15 if kind=='adc' else (a&15)<(b&15)+carry
                        flags=s['eflags']
                        if (v!=full&255 or bool(flags&1)!=(full>255 if kind=='adc' else full<0)
                                or bool(flags&0x800)!=not_in_signed_byte(signed) or bool(flags&0x10)!=auxiliary):
                            self.fail((kind,a,b,carry,v,flags))


def not_in_signed_byte(value):return not -128<=value<=127


class PassiveTraceTests(unittest.TestCase):
    def test_nonself_branch_reentry_checked_against_recorded_destination(self):
        ref=[dict(rip=0x1000,mnemonic='jmp',after=dict(rip=0x2000)),dict(rip=0x2000,mnemonic='push',after=dict(rip=0x2001))]
        trace='\n'.join(f'Trace 0: 123 [0/{pc:x}/0/0]' for pc in [0x1000,0x1000,0x2000])
        self.assertEqual(compare_prefix_trace(trace,ref,0x2001)['cross_checked_original_instruction_count'],2)

    def test_counter_cross_checks_rep_and_nonretired_sequential_reentries(self):
        reference=[dict(rip=0x1000,mnemonic='push'),dict(rip=0x1001,mnemonic='rep stosq'),dict(rip=0x1001,mnemonic='rep stosq')]
        trace='\n'.join(f'Trace 0: 123 [0/{pc:x}/0/0]' for pc in [0x1000,0x1000,0x1001,0x1001,0x1003])
        r=compare_prefix_trace(trace,reference,0x1003)
        self.assertEqual(r['cross_checked_original_instruction_count'],2)
        self.assertEqual(r['raw_tb_events'],4)
        self.assertFalse(r['independently_verified_register_effects_per_instruction'])

    def test_extra_control_flow_event_and_missing_record_rejected(self):
        ref=[dict(rip=0x1000,mnemonic='jne'),dict(rip=0x1001,mnemonic='mov')]
        for pcs in [[0x1000,0x1000,0x1001],[0x1000]]:
            trace='\n'.join(f'Trace 0: 123 [0/{pc:x}/0/0]' for pc in pcs)
            with self.assertRaises(ValueError):compare_prefix_trace(trace,ref,0x1004)
