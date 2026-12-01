"""Offline validation of architectural records, RSP pairs and native object graph."""
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,NX,walk
from ps5lab.globe_handoff_probe import OUT,PROC_INIT,HELPER_RETURN,decoder,instruction
from ps5lab.globe_handoff import add_low_mapping,LOW_FIELDS,laboratory_words
from ps5lab.globe_entry_probe import make_tables
from ps5lab.x86_effects import verify
from ps5lab.harness import sha256,write_json


def decode_registers(raw):
    names=['rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*(f'r{i}' for i in range(8,16)),
        'rip','eflags','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base','cr0','cr2','cr3','cr4','cr8','efer']
    sizes=[8]*17+[4]*7+[8]*9;data=bytes.fromhex(raw);at=0;state={}
    if len(data)<sum(sizes):raise ValueError('Short RSP register packet')
    for name,size in zip(names,sizes):state[name]=int.from_bytes(data[at:at+size],'little');at+=size
    return state


def main():
    out=OUT/'rf-corrected';r=json.loads((out/'report.json').read_text());run=Path(r['run_dir']);h=r['handoff']
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1];data=KERNEL.read_bytes();md=decoder()
    transcript=json.loads((out/'gdb-transcript.json').read_text());sends=[x['send'] for x in transcript if 'send' in x]
    assert sends.count('s')==223 and sends.count('c')==1
    assert not any(x.startswith(('M','X','P','G','Z0')) or x=='D' for x in sends)
    pairs=[];last=None;pending=None
    for index,row in enumerate(transcript[:-1]):
        if row.get('send')=='s':pending=last
        elif row.get('send')=='g':
            state=decode_registers(transcript[index+1]['receive'])
            if pending is not None:pairs.append((pending,state));pending=None
            last=state
    assert len(pairs)==len(r['steps'])==223
    retired=0;partial=0
    for index,step in enumerate(r['steps']):
        assert pairs[index]==(step['before'],step['after'])
        if index:assert r['steps'][index-1]['after']==step['before']
        i=instruction(md,loads,data,step['rip']);assert bytes(i.bytes).hex()==step['bytes_hex']
        reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
        verify(i,step['before'],step['after'],lambda at,n:reads[(at,n)],step['writes_after'])
        complete=not i.mnemonic.startswith('rep ') or step['after']['rip']==i.address+i.size
        assert complete==step['retired'];retired+=complete;partial+=not complete
    assert retired==215 and partial==8
    distinct={s['rip'] for s in r['steps'] if s['retired']}
    previous=json.loads((OUT.parent/'globe700-prefix/report.json').read_text())
    previous_rips={s['before']['rip'] for s in previous['steps']}
    assert len(distinct)==202 and len(distinct-previous_rips)==174
    assert r['process_thread_helper_completed'] and any(s['after']['rip']==HELPER_RETURN for s in r['steps'])
    assert r['stop_reason']=='stopped-before-unexplained-dependency'
    assert r['dependency']==dict(rip=0xffffffff80dec74b,reason='unmapped-or-unexplained-memory',address=0xffffffff846da000,size=4,write=False)
    assert r['final_registers']==r['steps'][-1]['after'] and r['final_registers']['rbx']==0xffffffff846da000
    assert not r.get('observer_error') and not r['kernel_exception_vectors'] and not r['timeout_reached'] and not r['trace_limit_reached']
    assert r['qemu_process_count']==1 and r['qemu_exit_code']==0
    for when in ('before_segments','after_segments'):
        assert {x['index']:x['sha256'] for x in r[when]}=={s['index']:s['sha256'] for s in loads}
    observed=(out/'observed-tables.bin').read_bytes()
    old,mapping=make_tables(h['segment_mapping'],(run/'loader.bin').stat().st_size);tables,mapping=add_low_mapping(old,mapping)
    assert len(observed)==len(tables)
    for va,m in mapping.items():
        got=walk(observed,va);pte=got['steps'][-1]['entry']
        assert got['physical']==m['pa'] and bool(pte&2)==m['writable'] and bool(pte&NX)==(not m['executable'])
    assert not walk(observed,0xffffffff846da000)['present']
    low=Path(r['low_page_final']['path']).read_bytes()
    assert all(low[a-0x9b000:a-0x9b000+8]==bytes(8) for a in LOW_FIELDS)
    proc=Path(r['proc0_final']['path']).read_bytes();thread=Path(r['thread0_final']['path']).read_bytes()
    assert sha256(r['proc0_final']['path'])==r['proc0_final']['sha256']
    assert sha256(r['thread0_final']['path'])==r['thread0_final']['sha256']
    procva=0xffffffff83e44de0;threadva=0xffffffff83e44750
    q=lambda raw,at:struct.unpack_from('<Q',raw,at)[0]
    assert q(thread,8)==procva and q(proc,0x10)==threadva and q(proc,0x18)==threadva+0x10
    assert struct.unpack_from('<I',proc,0xb38)[0]==1 and struct.unpack_from('<I',thread,0xe4)[0]==4
    words=laboratory_words(h['segment_mapping']);assert words==h['words']
    copied={0xffffffff8446d238:words['window_word'],0xffffffff8446d240:words['placement_component'],0xffffffff8446d248:words['physical_delta']}
    for at,value in copied.items():
        writes=[w for s in r['steps'] for w in s['writes_after'] if w['address']==at]
        assert len(writes)==1 and int.from_bytes(bytes.fromhex(writes[0]['bytes_hex']),'little')==value
    assert sha256(KERNEL)==EXPECTED and r['original_unchanged'] and r['qemu_unchanged']
    result=dict(schema='globe700-handoff-validation-v1',qemu_launched_by_verifier=False,
        original_retired_instructions=215,new_instructions_beyond_28=187,debugger_steps=223,
        distinct_original_instruction_addresses=202,new_distinct_addresses_beyond_previous_probe=174,
        partial_rep_events_not_counted_as_retired=8,all_rsp_before_after_pairs_match=True,
        defined_flags_including_rep_rf_verified=True,original_opcodes_verified=True,
        reads_and_memory_writes_verified=True,all_original_file_backed_segment_hashes_match=True,
        page_mappings_and_permissions_verified=len(mapping),three_scalar_inputs_copied_and_cleared=True,
        proc_thread_helper_completed=PROC_INIT,process_thread_graph_built_by_original_kernel=True,
        native_thread_links=dict(thread_proc=procva,proc_first_thread=threadva,proc_tail_link=threadva+0x10,proc_thread_count=1,thread_state_value=4),
        process_scheduling_or_userspace_demonstrated=False,first_init_function_completed=False,
        furthest_function=0xffffffff80dec710,stop_rip=r['dependency']['rip'],next_unmapped_address=r['dependency']['address'],
        original_inputs_unchanged=True,sony_original_boot_values_claimed=False)
    write_json(out/'validation.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':main()
