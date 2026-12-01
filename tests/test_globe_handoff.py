"""Independent integer fixtures and negative controls; no Sony execution."""
import copy
import importlib.util
import json
from pathlib import Path
import struct
import unittest

from ps5lab.globe_handoff import (window_base,physical_to_kernel,kernel_to_physical,
    laboratory_words,low_page,add_low_mapping,LOW_FIELDS)
from ps5lab.globe_entry_probe import make_tables,walk,NX
from ps5lab.x86_effects import predict,verify,Dependency

ROOT=Path(__file__).resolve().parents[1]


def decode(hexcode,address=0x1000):
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
    return next(md.disasm(bytes.fromhex(hexcode),address,count=1))


def state(**kw):
    result=dict.fromkeys(('rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*(f'r{i}' for i in range(8,16))),0)
    result.update(rip=0x1000,eflags=2,rsp=0x71000,cr0=0x80010033,cr3=0x200000,cr4=0x20,efer=0xd00,gs_base=0)
    result.update(kw);return result


class HandoffTests(unittest.TestCase):
    def test_tsc_aux_native_write_requires_opt_in_cpl0_and_zero_reserved_high_half(self):
        i=decode('0f30');r=state(rcx=0xc0000103,rax=0x1234,cs=0x20);mode=dict(_native_xstate_receipts=True)
        effect=predict(i,r,lambda a,n:bytes(n),system_state=mode)
        self.assertEqual(effect['system_effects'],[dict(kind='tsc-aux',value=0x1234)])
        self.assertEqual(effect['after'],dict(r,rip=0x1002))
        for registers,context in ((r,{}),(dict(r,cs=3),mode),(dict(r,rdx=1),mode)):
            with self.assertRaises(Dependency):predict(i,registers,lambda a,n:bytes(n),system_state=context)

    def test_xsetbv_requires_measured_capabilities_and_valid_user_xstate_mask(self):
        i=decode('0f01d1');r=state(rax=7,cr4=0x40020,cs=0x20)
        mode=dict(_native_xstate_receipts=True,_cpuid={(1,0):(0,0,1<<26,1<<25),(13,0):(7,576,832,0)})
        effect=predict(i,r,lambda a,n:bytes(n),system_state=mode)
        self.assertEqual(effect['after'],dict(r,rip=0x1003));self.assertEqual(effect['system_effects'],[dict(kind='xcr0',value=7)])
        for changed in (dict(rax=0),dict(rax=5),dict(rax=8),dict(rdx=1),dict(rcx=1),dict(cs=3),dict(cr4=0x20)):
            with self.assertRaises(Dependency):predict(i,dict(r,**changed),lambda a,n:bytes(n),system_state=mode)

    def test_native_fpu_control_initialization_and_clts(self):
        mode=dict(_native_xstate_receipts=True,_cpuid={(1,0):(0,0,1<<26,1<<25)})
        r=state(cr0=0x8001003b,cr4=0x200,rax=0x1234)
        self.assertEqual(predict(decode('0f06'),r,lambda a,n:bytes(n),system_state=mode)['after']['cr0'],r['cr0']&~8)
        r['cr0']&=~8
        init=predict(decode('dbe3'),r,lambda a,n:bytes(n),system_state=mode)
        self.assertEqual(init['system_effects'][0]['updates']['fcw'],0x37f)
        for code,raw,expected in (('d928',b'\x7f\x03',dict(fcw=0x37f)),('0fae10',b'\xc0\x9f\x00\x00',dict(mxcsr=0x9fc0))):
            effect=predict(decode(code),r,lambda at,n:raw[:n],system_state=mode)
            self.assertEqual(effect['system_effects'],[dict(kind='fpu-control',updates=expected)])
            with self.assertRaises(Dependency):predict(decode(code),dict(r,cr0=r['cr0']|8),lambda at,n:raw[:n],system_state=mode)

    def test_cpuid_xsave_enabled_size_uses_measured_component_offsets(self):
        mode=dict(_native_xstate_receipts=True,_xcr0=7,_cpuid_cr4=0x20,
            _cpuid={(13,0):(7,576,832,0),(13,2):(256,576,0,0)})
        r=state(rax=13,rcx=0,cr4=0x40020)
        effect=predict(decode('0fa2'),r,lambda a,n:bytes(n),system_state=mode)
        self.assertEqual((effect['after']['rax'],effect['after']['rbx'],effect['after']['rcx']),(7,832,832))
        with self.assertRaises(Dependency):predict(decode('0fa2'),r,lambda a,n:bytes(n),system_state=dict(mode,_xcr0=15))

    def test_rdtsc_requires_measured_sample_and_zero_extends_halves(self):
        insn=decode('0f31');before=state(rax=0xffffffffffffffff,rdx=0xffffffffffffffff)
        mode=dict(_sony_tmr_hle_continue=True,_native_tsc_sample=dict(rip=0x1000,value=0x1234567889abcdef))
        after=predict(insn,before,lambda a,n:bytes(n),system_state=mode)['after']
        self.assertEqual(after,dict(before,rax=0x89abcdef,rdx=0x12345678,rip=0x1002))
        for context,registers in (({},before),(dict(_sony_tmr_hle_continue=True),before),
                                  (dict(mode,_native_tsc_sample=dict(rip=0x1002,value=1)),before),
                                  (mode,dict(before,cr4=before['cr4']|4,cs=3)),
                                  (mode,dict(before,efer=before['efer']|0x1000))):
            with self.assertRaises(Dependency):predict(insn,registers,lambda a,n:bytes(n),system_state=context)

    def test_one_operand_signed_imul_high_half_width_and_overflow(self):
        i=decode('48f7ea');before=state(rax=0xfffffffffffffff9,rdx=3,eflags=0x8d7)
        effect=predict(i,before,lambda a,n:bytes(n));after=effect['after']
        self.assertEqual((after['rax'],after['rdx']),(0xffffffffffffffeb,0xffffffffffffffff))
        self.assertEqual(after['eflags']&0x801,0);self.assertEqual(effect['flags_mask'],~0xd4)
        out=predict(i,state(rax=1<<63,rdx=0xffffffffffffffff),lambda a,n:bytes(n))['after']
        self.assertEqual((out['rax'],out['rdx'],out['eflags']&0x801),(1<<63,0,0x801))
        out=predict(decode('f7eb'),state(rax=0x12345678ffffffff,rbx=2,rdx=0x8888888800000000),lambda a,n:bytes(n))['after']
        self.assertEqual((out['rax'],out['rdx']),(0xfffffffe,0xffffffff))
        for code,expected_rax,expected_rdx in (('66f7eb',0x123456780000ffeb,0x888888880000ffff),
                                             ('f6eb',0x123456780000ffeb,0x8888888800000000)):
            out=predict(decode(code),state(rax=0x123456780000fff9,rbx=3,rdx=0x8888888800000000),lambda a,n:bytes(n))['after']
            self.assertEqual((out['rax'],out['rdx']),(expected_rax,expected_rdx))

    def test_bmi2_shifts_mask_count_zero_extend_and_preserve_flags(self):
        # SHLX EDX,ESI,EDX; SHRX EDX,ESI,EDX; SARX EDX,ESI,EDX.
        for code,expected in [('c4e269f7d6',0x80000002),('c4e26bf7d6',0x60000000),('c4e26af7d6',0xe0000000)]:
            i=decode(code)
            r=state(rsi=0xc0000001,rdx=33,eflags=0xad7)
            out=predict(i,r,lambda a,n:bytes(n))['after']
            self.assertEqual(out['rdx'],expected)
            self.assertEqual(out['eflags'],r['eflags'])
            out=predict(i,state(rsi=0xc0000001,rdx=32,eflags=0xad7),lambda a,n:bytes(n))['after']
            self.assertEqual(out['rdx'],0xc0000001)

    def test_debugctl_requires_supported_controls_and_measured_read_state(self):
        wr=decode('0f30');rd=decode('0f32');r=state(rcx=0x1d9,rax=1)
        mode={'_sony_tmr_hle_continue':True}
        self.assertEqual(predict(wr,r,lambda a,n:bytes(n),system_state=mode)['system_effects'],
                         [dict(kind='architectural-msr',msr=0x1d9,value=1)])
        for changed in (dict(rax=2),dict(rdx=1),dict(cs=3)):
            with self.assertRaises(Dependency):predict(wr,dict(r,**changed),lambda a,n:bytes(n),system_state=mode)
        with self.assertRaises(Dependency):predict(wr,r,lambda a,n:bytes(n))
        with self.assertRaises(Dependency):predict(rd,r,lambda a,n:bytes(n),system_state=mode)
        mode['_architectural_msr']={0x1d9:1}
        after=predict(rd,r,lambda a,n:bytes(n),system_state=mode)['after']
        self.assertEqual((after['rax'],after['rdx']),(1,0))

    def test_debug_register_read_requires_measured_state_and_no_general_detect(self):
        i=decode('0f21c0');r=state()
        with self.assertRaises(Dependency):predict(i,r,lambda a,n:bytes(n))
        mode={'_sony_tmr_hle_continue':True,'_debug_registers':{'dr0':0x12345000,'dr7':0x400}}
        out=predict(i,r,lambda a,n:bytes(n),system_state=mode)['after']
        self.assertEqual(out['rax'],0x12345000)
        self.assertEqual(out['eflags'],r['eflags'])
        mode['_debug_registers']['dr7']|=1<<13
        with self.assertRaises(Dependency):predict(i,r,lambda a,n:bytes(n),system_state=mode)

    def test_descriptor_stores_use_measured_long_mode_layout(self):
        bank=dict(gdt_base=0xffffffff8446d250,gdt_limit=0x67,idt_base=0xffffffff8446bf70,idt_limit=0xfff,ldt=0,tr=0x48)
        mode={'_descriptor_registers':bank}
        for code,raw in (('0f0107','670050d24684ffffffff'),('0f010f','ff0f70bf4684ffffffff'),('0f0007','0000'),('0f000f','4800')):
            i=decode(code);r=state(rdi=0x70000)
            out=predict(i,r,lambda a,n:bytes(n),system_state=mode)
            self.assertEqual(out['writes'],[dict(address=0x70000,bytes_hex=raw)])
            self.assertEqual(out['after']['eflags'],r['eflags'])
            with self.assertRaises(Dependency):predict(i,r,lambda a,n:bytes(n))
            with self.assertRaises(Dependency):predict(i,dict(r,cs=3,cr4=r['cr4']|(1<<11)),lambda a,n:bytes(n),system_state=mode)

    def test_pushfq_stores_flags_without_rf_vm_and_preserves_live_flags(self):
        r=state(eflags=0x30046)
        out=predict(decode('9c'),r,lambda a,n:bytes(n))
        self.assertEqual(out['writes'],[dict(address=r['rsp']-8,bytes_hex='4600000000000000')])
        self.assertEqual(out['after']['rsp'],r['rsp']-8)
        self.assertEqual(out['after']['eflags'],r['eflags'])

    def test_cli_clears_if_only_in_admitted_ring_zero_context(self):
        i=decode('fa');r=state(eflags=0x246)
        out=predict(i,r,lambda a,n:bytes(n))['after']
        self.assertEqual(out['eflags'],0x46)
        with self.assertRaises(Dependency):predict(i,dict(r,cs=3),lambda a,n:bytes(n))

    def test_register_bit_updates_use_masked_index_and_old_bit_in_cf(self):
        for code,expected in (('480fb3c7',0),('480fabc7',16),('480fbbc7',0)):
            out=predict(decode(code),state(rdi=16,rax=68,eflags=0x42),lambda a,n:bytes(n))
            self.assertEqual(out['after']['rdi'],expected)
            self.assertEqual(out['after']['eflags']&0x41,0x41)
        with self.assertRaises(Dependency):predict(decode('480fb307'),state(),lambda a,n:bytes(n))

    def test_backward_rep_memmove_safe_overlap_and_partial_progress(self):
        data=bytes(range(64));read=lambda a,n:data[a-0x1000:a-0x1000+n]
        r=state(rdi=0x1017,rsi=0x100f,rcx=16,eflags=0x402)
        out=predict(decode('f3a4'),r,read)
        self.assertEqual(out['writes'],[dict(address=0x1008,bytes_hex=data[:16].hex())])
        self.assertEqual((out['after']['rdi'],out['after']['rsi']),(0x1007,0xfff))
        part=predict(decode('f3a4'),r,read,rep_count=4)
        self.assertEqual(part['writes'],[dict(address=0x1014,bytes_hex=data[12:16].hex())])
        self.assertEqual(part['after']['rcx'],12)
        with self.assertRaises(Dependency):predict(decode('f3a4'),dict(r,rdi=0x1007),read)
        self.assertEqual(predict(decode('fd'),state(),read)['after']['eflags'],0x402)

    def test_invlpg_computes_linear_address_without_reading_target(self):
        r=state(rax=0xffff800012345000)
        out=predict(decode('0f0138'),r,lambda a,n:(_ for _ in ()).throw(AssertionError('INVLPG must not read memory')))
        self.assertEqual(out['reads'],[])
        self.assertEqual(out['system_effects'][0]['address'],r['rax'])
        with self.assertRaises(Dependency):predict(decode('0f0138'),dict(r,cs=3),lambda a,n:bytes(n))

    def test_scalar_window_and_signed_delta_translation_roundtrip(self):
        self.assertEqual(window_base(0),(0xffffffff80000000,510))
        delta=0xfdf0000
        self.assertEqual(physical_to_kernel(0x10000000,0,delta),0xffffffff80210000)
        self.assertEqual(kernel_to_physical(0xffffffff846d9bf7,0,delta),0x144c9bf7)
        self.assertEqual(physical_to_kernel(kernel_to_physical(0xffffffff83631030,0,delta),0,delta),0xffffffff83631030)

    def test_inconsistent_physical_segments_rejected_not_silently_adjusted(self):
        plan=dict(segments=[dict(link_vaddr=0xffffffff80210000,staging_physical=0x10000000,memory_bytes=4096),
                            dict(link_vaddr=0xffffffff80211000,staging_physical=0x10003000,memory_bytes=4096)])
        with self.assertRaises(ValueError):laboratory_words(plan)

    def test_three_unaligned_qwords_and_nx_mapping_preserve_legacy_tables(self):
        words=dict(window_word=0x1122334455667788,placement_component=0x1234,physical_delta=0xfdf0000)
        raw=low_page(words)
        self.assertEqual(raw[0xf4c:0xf54].hex(),'8877665544332211')
        self.assertEqual(struct.unpack_from('<Q',raw,0x6f4)[0],0xfdf0000)
        tables,mapping=make_tables(dict(segments=[]),512);original=bytes(tables)
        new,m=add_low_mapping(tables,mapping)
        self.assertEqual(tables,original);self.assertNotIn(0x9b000,mapping)
        self.assertEqual(walk(new,0x9bf4c)['physical'],0x9bf4c)
        self.assertTrue(walk(new,0x9bf4c)['steps'][-1]['entry']&NX)
        with self.assertRaises(ValueError):add_low_mapping(new,m)


class EffectTests(unittest.TestCase):
    def test_partial_register_and_32bit_zero_extension(self):
        s=state(rax=0xffffffffffffffff,rbx=0x123456789abcdef0)
        result=predict(decode('89d8'),s,lambda a,n:bytes(n))['after']
        self.assertEqual(result['rax'],0x9abcdef0)
        result=predict(decode('b47a'),s,lambda a,n:bytes(n))['after']
        self.assertEqual(result['rax'],0xffffffffffff7aff)

    def test_call_return_memory_and_stack_effects(self):
        s=state();result=predict(decode('e8fb0f0000'),s,lambda a,n:bytes(n))
        self.assertEqual(result['after']['rip'],0x2000)
        self.assertEqual(result['after']['rsp'],0x70ff8)
        self.assertEqual(result['writes'],[dict(address=0x70ff8,bytes_hex='0510000000000000')])
        ret=predict(decode('c3',0x2000),result['after'],lambda a,n:bytes.fromhex('0510000000000000'))
        self.assertEqual(ret['after']['rip'],0x1005);self.assertEqual(ret['after']['rsp'],0x71000)

    def test_unsigned_carry_and_signed_overflow_choose_correct_branches(self):
        s=state(rax=0x7fffffffffffffff)
        result=predict(decode('4883c001'),s,lambda a,n:bytes(n))['after']
        self.assertEqual(result['rax'],0x8000000000000000)
        self.assertTrue(result['eflags']&0x800);self.assertFalse(result['eflags']&1)
        self.assertEqual(predict(decode('7005'),result,lambda a,n:bytes(n))['after']['rip'],0x1007)
        result=predict(decode('4883f801'),state(rax=0),lambda a,n:bytes(n))['after']
        self.assertTrue(result['eflags']&1)
        self.assertEqual(predict(decode('7205'),result,lambda a,n:bytes(n))['after']['rip'],0x1007)

    def test_segmented_or_unsupported_instruction_stops_before_execution(self):
        with self.assertRaises(Dependency):predict(decode('65488b042500000000'),state(),lambda a,n:bytes(n))
        with self.assertRaises(Dependency):predict(decode('0f32'),state(),lambda a,n:bytes(n))

    def test_rep_iteration_not_confused_with_full_instruction_retirement(self):
        insn=decode('f348ab');s=state(rcx=3,rdi=0x8000,rax=0x1234)
        p=predict(insn,s,lambda a,n:bytes(n),rep_count=1)
        self.assertEqual(p['after']['rip'],0x1000);self.assertEqual(p['after']['rcx'],2)
        self.assertEqual(p['after']['rdi'],0x8008);self.assertEqual(len(bytes.fromhex(p['writes'][0]['bytes_hex'])),8)
        self.assertEqual(p['after']['eflags'],0x10002)
        self.assertTrue(verify(insn,s,p['after'],lambda a,n:bytes(n),p['writes']))
        bad=dict(p['after'],rdi=0x8010)
        with self.assertRaises(ValueError):verify(insn,s,bad,lambda a,n:bytes(n),p['writes'])

    def test_archived_rep_rf_stop_is_validated_without_another_qemu(self):
        path=ROOT/'evidence/globe700-handoff/gdb-transcript.json'
        if not path.exists():return
        t=json.loads(path.read_text());names=['rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*(f'r{i}' for i in range(8,16)),
            'rip','eflags','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base','cr0','cr2','cr3','cr4','cr8','efer']
        sizes=[8]*17+[4]*7+[8]*9;states=[]
        for index,row in enumerate(t[:-1]):
            if row.get('send')!='g':continue
            raw=bytes.fromhex(t[index+1]['receive']);at=0;s={}
            for name,size in zip(names,sizes):s[name]=int.from_bytes(raw[at:at+size],'little');at+=size
            states.append(s)
        before,after=states[-2:]
        self.assertEqual((before['eflags'],after['eflags']),(2,0x10002))
        writes=[dict(address=before['rdi'],bytes_hex=t[-1]['receive'])]
        self.assertTrue(verify(decode('f348ab',before['rip']),before,after,lambda a,n:bytes(n),writes))
        bad=dict(after,eflags=2)
        with self.assertRaises(ValueError):verify(decode('f348ab',before['rip']),before,bad,lambda a,n:bytes(n),writes)

    def test_real_saved_observation_rejects_missing_stores_and_false_control_state(self):
        path=ROOT/'evidence/globe700-handoff/rf-corrected/report.json'
        if not path.exists():return  # The other tests cover the checker before one-use execution.
        r=json.loads(path.read_text());step=next(s for s in r['steps'] if s['writes_after'])
        i=decode(step['bytes_hex'],step['rip']);reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
        self.assertTrue(verify(i,step['before'],step['after'],lambda at,n:reads[(at,n)],step['writes_after']))
        with self.assertRaises(ValueError):verify(i,step['before'],step['after'],lambda at,n:reads[(at,n)],[])
        bad=dict(step['after'],cr3=0)
        with self.assertRaises(ValueError):verify(i,step['before'],bad,lambda at,n:reads[(at,n)],step['writes_after'])


class DerivedRelocationTests(unittest.TestCase):
    def test_bounds_overlap_and_nonzero_bias_are_checked_on_independent_data(self):
        spec=importlib.util.spec_from_file_location('globe_derived_test',ROOT/'scripts/test-globe-derived-relocations.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        loads=[dict(vaddr=0x1000,filesz=16,memsz=32,offset=0)]
        rs=[dict(type=8,symbol=0,target=0x1020,addend=0x1010)]
        raw=module.derive(b'original fixture',loads,rs,0x1040,bias=0x2000)
        self.assertEqual(raw[:16],b'original fixture');self.assertEqual(struct.unpack_from('<Q',raw,32)[0],0x3010)
        with self.assertRaises(ValueError):module.derive(b'original fixture',loads,rs,0x1020)
        with self.assertRaises(ValueError):module.derive(b'original fixture',loads,rs+rs,0x1040)


if __name__=='__main__':unittest.main()
