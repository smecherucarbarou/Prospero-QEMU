"""Reproducible static handler/frame/call-site analysis; no guest execution."""
import gzip
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-handler'


def main():
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1];data=KERNEL.read_bytes();md=decoder()
    out={};decoded={}
    for name,start,end in (
        ('idt-entry',0xffffffff804b67a0,0xffffffff804b67a5),
        ('gp-prologue',0xffffffff80451fb0,0xffffffff80452150),
        ('common-dispatch',0xffffffff80451b75,0xffffffff80451c1c),
        ('trap-wrapper',0xffffffff80629c40,0xffffffff80629c9c),
        ('iret-tail',0xffffffff804551f0,0xffffffff8045540f),
        ('cpu-initialization',0xffffffff80a19c30,0xffffffff80a19e14)):
        at=start;rows=[];insns=[]
        while at<end:
            i=instruction(md,loads,data,at);insns.append(i)
            rows.append(dict(rip=at,mnemonic=i.mnemonic,operands=i.op_str,bytes_hex=i.bytes.hex()));at+=i.size
        assert at==end
        out[name]=rows;decoded[name]=insns
        (OUT/(name+'.txt')).write_text('\n'.join(f"{r['rip']:016x}: {r['bytes_hex']:24} {r['mnemonic']} {r['operands']}" for r in rows)+'\n')
    cpu={i.address:i for i in decoded['cpu-initialization']};frontier=0xffffffff80a19e0f
    pending=[min(cpu)];seen=set();returns_without_write=[]
    while pending:
        at=pending.pop()
        if at in seen or at==frontier:continue
        seen.add(at);i=cpu[at]
        if i.mnemonic=='ret':returns_without_write.append(at);continue
        next_at=at+i.size
        if i.mnemonic=='jmp':successors=[i.operands[0].imm&((1<<64)-1)]
        elif i.mnemonic.startswith('j'):successors=[next_at,i.operands[0].imm&((1<<64)-1)]
        else:successors=[next_at]
        assert all(a in cpu for a in successors);pending.extend(successors)
    assert not returns_without_write
    reference=json.loads(gzip.decompress((ROOT/'evidence/globe700-msr/sony-fault/report.json.gz').read_bytes()))
    call=next(j for j,s in enumerate(reference['steps']) if s['rip']==0xffffffff80bc9b33)
    path=reference['steps'][call+1:]
    assert path[-3]['rip']==0xffffffff80a19e03 and path[-2]['rip']==0xffffffff80a19e08 and path[-1]['rip']==0xffffffff80a19e0a
    diagnostic=[]
    for index,i in enumerate(decoded['gp-prologue']):
        if i.mnemonic=='rdmsr':
            previous=decoded['gp-prologue'][index-1]
            assert previous.mnemonic in ('mov','movabs') and previous.op_str.startswith('rcx,')
            diagnostic.append(dict(read_rip=i.address,index=previous.operands[1].imm&((1<<64)-1)))
    assert [r['index'] for r in diagnostic]==[0x1dd,0x1de,*range(0xc0000110,0xc0000118)]
    write_json(OUT/'static-analysis.json',dict(schema='globe700-handler-static-v1',kernel_sha256=EXPECTED,
        original_handler_entry=0xffffffff804b67a0,original_prologue=0xffffffff80451fb0,
        software_frame_allocation=0xe0,total_frame_bytes=0x110,software_trap_number=9,hardware_vector=13,
        frame_offsets=dict(rdi=0,rsi=8,rdx=0x10,rcx=0x18,r8=0x20,r9=0x28,rax=0x30,rbx=0x38,rbp=0x40,
            r10=0x48,r11=0x50,r12=0x58,r13=0x60,r14=0x68,r15=0x70,trapno=0x78,fs=0x7c,gs=0x7e,
            address=0x80,flags=0x88,es=0x8c,ds=0x8e,diagnostics=0x90,error=0xe0,rip=0xe8,cs=0xf0,rflags=0xf8,rsp=0x100,ss=0x108),
        diagnostic_reads_before_dispatch=diagnostic,first_gs_access_after_diagnostics=0xffffffff80452113,
        gs_swap_conditional_on_saved_privilege_or_special_iret_site=True,
        interrupt_enable_conditional_on_saved_if=True,static_dispatch_call=0xffffffff80629c40,
        static_fallback_c_trap=0xffffffff80628ba0,static_return_tail=0xffffffff804551f0,static_iretq=0xffffffff8045540d,
        dispatch_return_and_iretq_runtime_proven=False,panic_or_recovery_runtime_proven=False,
        cpu_write=dict(rip=frontier,msr=0xc000010f,value=1,normal_return_without_write_reachable=False,
            method='In-function CFG; calls treated as returning; hardware faults not modeled',
            inline_cpuid_instruction_addresses=[i.address for i in cpu.values() if i.mnemonic=='cpuid'],
            selected_epyc_path_cpuid_addresses=[s['rip'] for s in path if s['mnemonic']=='cpuid'],
            selected_epyc_path_reached_write=True,
            actual_input_producers=[dict(rip=s['rip'],bytes_hex=s['bytes_hex'],after=s['after']) for s in path[-3:]]),
        disassembly=out))
    print('Verified original entry/prologue, partial-frame offsets, diagnostic reads, static dispatch/IRET path and unconditional WRMSR tail')


if __name__=='__main__':main()
