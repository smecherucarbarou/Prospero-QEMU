"""Static Sony MSR consumers; no hardware semantics inferred from a constant."""
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.harness import ROOT,sha256,write_json


def main():
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1];data=KERNEL.read_bytes()
    needle=b'\xb9'+struct.pack('<I',0xc000010f);candidates=[]
    for segment in loads:
        if not segment['flags']&1:continue
        start=segment['offset'];end=start+segment['filesz'];at=data.find(needle,start,end)
        while at>=0:
            candidates.append(dict(rip=segment['vaddr']+at-start,file_offset=at,bytes_hex=data[at:at+10].hex()))
            at=data.find(needle,at+1,end)
    assert {r['rip'] for r in candidates}=={0xffffffff80628d51,0xffffffff80a19e0a}
    md=decoder();trace=[];at=0xffffffff80628d27
    while at<0xffffffff80628d77:
        i=instruction(md,loads,data,at);trace.append(dict(rip=at,mnemonic=i.mnemonic,operands=i.op_str,bytes_hex=i.bytes.hex()));at+=i.size
    msr_ops=[r['mnemonic'] for r in trace if r['mnemonic'] in ('rdmsr','wrmsr')]
    assert msr_ops==['rdmsr','rdmsr','wrmsr','wrmsr']
    selectors=[r['operands'] for r in trace if r['mnemonic']=='mov' and r['operands'].startswith('ecx, ')]
    assert selectors==['ecx, 0x1db','ecx, 0x1dc','ecx, 0xc000010f','ecx, 0x1d9']
    out=ROOT/'evidence/globe700-msr'
    (out/'trace-path-consumer.txt').write_text('\n'.join(f"{r['rip']:016x}: {r['bytes_hex']:22} {r['mnemonic']} {r['operands']}" for r in trace)+'\n')
    write_json(out/'literal-analysis.json',dict(schema='globe700-debugextn-consumers-v1',kernel_sha256=EXPECTED,
        executable_immediate_candidates=candidates,scan_scope='B9 + immediate only; indirect index construction not excluded',
        static_trace_path=trace,ordered_msr_selectors=[0x1db,0x1dc,0xc000010f,0x1d9],
        second_consumer_runtime_executed=False,trace_trap_role_is_inference=True,
        inference='Candidate trap handler branches on trap type 10, reads legacy last-branch source/target MSRs, writes 1 to DBG_EXTN_CFG and then 1 to DEBUGCTL; consistent with debug-record rearming',
        sony_bit_zero_hardware_effect_recovered=False,absence_of_later_reads_proven=False,state_only_model_justified=False))
    print('Two literal consumers; additional static LBR rearming context preserved; no Sony bit-zero semantics established')


if __name__=='__main__':main()
