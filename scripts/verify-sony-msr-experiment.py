"""Independent raw-RSP replay, QMP readback joins and actual native EFI result."""
import gzip
import importlib.util
import json
from pathlib import Path
import re
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.sony_msr_probe import OUT,QEMU
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,walk
from ps5lab.globe_preload_probe import PreloadMemory
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_handoff_probe import decoder

def read(path):
    raw=path.read_bytes() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes())
    return json.loads(raw)

def main():
    spec=importlib.util.spec_from_file_location('independent_rsp',ROOT/'scripts/verify-globe-preload.py')
    v=importlib.util.module_from_spec(spec);spec.loader.exec_module(v)
    r=read(OUT/'execution/report.json');profile=read(OUT/'profiles/cpuid-hypervisor-profile.json')
    proof=v.verify_capture(OUT/'execution',previous_frontier=15806,synthetic_sony=True,cpu_profile=profile)
    assert r['qemu_sha256']==sha256(QEMU) and sha256(KERNEL)==EXPECTED
    qmp=read(OUT/'execution/qmp.json')
    responses=iter(x['return'] for x in qmp if isinstance(x.get('return'),str))
    joined=0
    for step in r['steps']:
        if 'system_hmp_after' in step:
            assert any(text==step['system_hmp_after'] for text in responses)
            joined+=1
    assert any(text==r['stop_registers_hmp'] for text in responses)
    control=next(s for s in r['steps'] if s['rip']==0xffffffff80a19e0f)
    assert 'PS5LAB_SYNTHETIC_SONY_CONTROL=0000000000000001' in control['system_hmp_after']
    # Compare the common prefix as observations, not by adding run counts.
    strict=read(ROOT/'evidence/globe700-lbr/execution/report.json')
    prefix_keys=('rip','bytes_hex','before','after','reads','writes_after','retired')
    for a,b in zip(strict['steps'],r['steps']):
        assert all(a[k]==b[k] for k in prefix_keys)
    prefix_events=len(strict['steps'])
    assert sum(s['retired'] for s in r['steps'][:prefix_events])==15806
    plan=r['handoff']['plan'];run=Path(r['run_dir'])
    memory=PreloadMemory(inspect_elf64(KERNEL),KERNEL.read_bytes(),r['handoff']['words'],plan,
        (run/'preload_path.bin').read_bytes()[:plan['preload_bytes']])
    callback=next(s for s in r['steps'] if s['rip']==0xffffffff80bc9e65)
    buffer=callback['before']['rsi'];index_address=callback['before']['rdx']
    efi_output=None
    for step in r['steps']:
        for w in step['writes_after']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        if step['mnemonic']=='ret' and step['after']['rip']==0xffffffff80bc9e67:
            count=struct.unpack('<i',memory.read(index_address,4))[0]
            efi_output=dict(next_empty_index=count,intervals=[list(struct.unpack('<QQ',memory.read(buffer+n*8,16))) for n in range(0,count,2)])
    assert efi_output==dict(next_empty_index=4,intervals=[[0x100000,0x144ca000],[0x14544000,0x1ffe0000]])
    index=struct.unpack('<i',memory.read(index_address,4))[0]
    intervals=[list(struct.unpack('<QQ',memory.read(buffer+offset*8,16))) for offset in range(0,index+1,2)]
    assert intervals==[[0x100000,0x144c6000],[0x14544000,0x1ffe0000]],(hex(buffer),index,intervals)
    additional_reserved=struct.unpack('<Q',memory.read(0xffffffff8446d160,8))[0];assert additional_reserved==0x4000
    max_pfn=struct.unpack('<Q',memory.read(0xffffffff844a6b88,8))[0];assert max_pfn==32760
    final=r['final_registers'];c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1]
    data=KERNEL.read_bytes();at=r['dependency']['rip'];offset=file_offset(loads,at,15)
    insn=next(decoder().disasm(data[offset:offset+15],at,count=1))
    assert at==0xffffffff808c483f and insn.mnemonic=='mov' and r['dependency']['address']==0xffff80000009b6c4
    tables=(run/'tables.bin').read_bytes();assert not walk(tables,r['dependency']['address'])['present']
    window_start=0xffffffff808c47f0;start=file_offset(loads,window_start,0xa0)
    lines=[f'{i.address:016x}: {i.bytes.hex():24} {i.mnemonic} {i.op_str}'
        for i in decoder().disasm(data[start:start+0xa0],window_start)]
    (OUT/'next-dependency.txt').write_text('\n'.join(lines)+'\n')
    secondary=next(s for s in r['steps'] if s['rip']==0xffffffff80bc9f12)
    secondary_return=next(s for s in r['steps'] if s['mnemonic']=='ret' and s['after']['rip']==0xffffffff80bc9f15)
    returns=[];stack=[]
    for number,s in enumerate(r['steps']):
        if s['mnemonic']=='call':stack.append(dict(call_rip=s['rip'],entry=s['after']['rip'],return_rip=s['rip']+len(bytes.fromhex(s['bytes_hex'])),caller_rsp=s['before']['rsp']))
        if s['mnemonic']=='ret' and stack:
            frame=stack[-1]
            if (frame['return_rip'],frame['caller_rsp'])==(s['after']['rip'],s['after']['rsp']):
                returns.append(dict(**stack.pop(),ret_rip=s['rip'],step=number))
    proof.update(qmp_readbacks_joined=joined,common_strict_prefix_retired=15806,
        common_strict_prefix_rsp_events=prefix_events,
        experimental_total_retired=r['verified_instruction_count'],
        instructions_at_or_after_assumed_wrmsr=r['verified_instruction_count']-15806,
        synthetic_model_enabled_for_entire_run=True,counts_from_one_process_only=True,
        cpu_init_returned=any(x['return_rip']==0xffffffff80bc9b38 for x in returns),
        main_init_returned=any(x['entry']==0xffffffff80bc9030 for x in returns),
        completed_routines=r['completed_routines'],matched_call_returns=returns,
        native_efi=dict(buffer=buffer,index_address=index_address,last_start_index=index,intervals=intervals,
            efi_callback_output=efi_output,
            later_native_callback=dict(call_rip=secondary['rip'],thunk=secondary['after']['rip'],
                input_kib=secondary['before']['rdi'],return_rip=secondary_return['rip'],
                returned_end=secondary_return['after']['rax'],additional_reserved_bytes=additional_reserved,
                reserved_counter_global=0xffffffff8446d160),
            max_pfn_global=0xffffffff844a6b88,max_pfn=max_pfn,
            source='Reconstructed solely from independently verified guest write/readbacks; not injected intervals'),
        next_dependency=dict(rip=at,bytes_hex=insn.bytes.hex(),instruction=f'{insn.mnemonic} {insn.op_str}',
            virtual_address=r['dependency']['address'],mapping_present=False,access_bytes=8,
            registers=final,faulting_instruction_executed=False,page_fault_observed=False,
            low_physical_coordinate_if_expected_dmap=0x9b6c4,
            unresolved='No installed mapping and no authoritative ownership/value contract for this low-memory qword'),
        original_recursive_gp_observed=False,sony_userspace=False,strict_baseline_total=15842)
    assert proof['cpu_init_returned'] and not proof['main_init_returned']
    write_json(OUT/'independent-execution.json',proof)
    print(json.dumps(dict(retired=proof['experimental_total_retired'],after_first_assumed_write=proof['instructions_at_or_after_assumed_wrmsr'],
        native_efi_intervals=intervals,cpu_init_returned=True,main_init_returned=False,matched_call_returns=len(returns),
        qmp_readbacks_joined=joined,next_rip=hex(at))))

if __name__=='__main__':main()
