"""Offline evidence verification and return to the unresolved boot contract.

Never starts QEMU. Reads the single completed attempt and the original ELF/kdata.
"""
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64, file_offset
from ps5lab.globe_entry_probe import OUT, KERNEL, EXPECTED, ENTRY, FRONTIER, TOP, NX, prepare, walk
from ps5lab.harness import sha256, write_json


def main():
    r=json.loads((OUT/'report.json').read_text());run=Path(r['run_dir'])
    transcript=json.loads((OUT/'gdb-transcript.json').read_text())
    sends=[x['send'] for x in transcript if 'send' in x]
    assert sends.count('s')==4 and sends.count('c')==1
    assert not any(c.startswith(('M','X','P','G','Z0')) or c=='D' for c in sends)
    assert r['verified_instruction_count']==4 and r['first_instruction_executed']
    assert r['qemu_process_count']==1 and r['qemu_exit_code']==0
    assert not r['timeout_reached'] and not r['trace_limit_reached'] and not r['kernel_exception_vectors']
    assert r['stop_reason']=='stopped-before-unknown-loader-argument'
    contract=inspect_elf64(KERNEL);loads=[s for s in contract['program_headers'] if s['type']==1]
    with KERNEL.open('rb') as source:
        pc=ENTRY
        for i,step in enumerate(r['steps']):
            raw=bytes.fromhex(step['bytes_hex']);source.seek(file_offset(loads,pc,len(raw)))
            assert source.read(len(raw))==raw
            assert step['before']['rip']==pc and step['after']['rip']==pc+len(raw)
            if i:assert r['steps'][i-1]['after']==step['before']
            pc+=len(raw)
    assert pc==FRONTIER and r['final_registers']['rsp']==TOP
    assert r['write_target_before']=='0000' and r['steps'][0]['effect']['write_target_after']=='3412'
    assert r['steps'][1]['after']['rsp']==TOP-8
    assert r['steps'][2]['after']['rsp']==TOP and r['steps'][2]['after']['eflags']==2
    assert r['steps'][3]['before']['rbp']==0 and r['steps'][3]['after']['rbp']==TOP
    for when in ('before','after'):
        observed={s['index']:s['sha256'] for s in r[when+'_segments']}
        assert all(observed[s['index']]==s['sha256'] for s in loads)
    # Rebuild and inspect only; no second CPU/guest execution.
    _,loader,tables,mapping,handoff=prepare()
    assert sha256(loader)==r['synthetic_handoff']['loader_sha256']
    write_json(OUT/'handoff-notes.json',dict(
        measured_fields_changed=False,additional_execution=False,
        original_planned_description=r['synthetic_handoff']['stack']['initial_contents'],
        clarified_description=handoff['stack']['initial_contents'],
        nested_segment_mapping_scope='The nested segment_mapping retains the old raw staging plan and its non-execution flags. It supplies address offsets only. The separate authorization and top-level synthetic handoff govern this new four-step experiment, which creates page tables and enters through the source-built loader.',
        explanation='The original zero-RAM wording was a plan annotation, not a memory observation. Source-built loader PUSH 2/POPFQ leaves 2 at 0x70ff8 before kernel entry. The kernel PUSH is verified by RSP/RIP changes, without claiming a changed memory value there. Original run reports and loader bytes are preserved.'))
    observed=(run/'observed-tables.bin').read_bytes()
    assert len(observed)==len(tables)
    for va,m in mapping.items():
        translated=walk(observed,va)
        assert translated['physical']==m['pa']
        pte=translated['steps'][-1]['entry']
        assert bool(pte&2)==m['writable'] and bool(pte&NX)==(not m['executable'])
    assert not walk(observed,TOP+4)['present'] and not walk(observed,0x9bf4c)['present']
    (OUT/'tables-before.bin').write_bytes(tables)
    (OUT/'tables-after.bin').write_bytes(observed)
    (OUT/'source-built-loader.bin').write_bytes(loader.read_bytes())
    bad=[x for x in contract['relocations'] if not x['target_in_declared_load_memory']]
    kdata=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin';ksha=sha256(kdata);kd=kdata.read_bytes()
    ro=next(s for s in loads if s['flags']==4);slide=0xffffffff94ad0000-ro['vaddr'];comparisons=[]
    for adjustment in (0,-4096):
        counts=Counter()
        for x in bad:
            pos=x['target']-ro['vaddr']+adjustment
            if not 0<=pos<=len(kd)-8:counts['outside_available_kdata']+=1;continue
            value=struct.unpack_from('<Q',kd,pos)[0]
            expected=(x['addend']+slide)&((1<<64)-1)
            counts['equals_addend_plus_candidate_slide' if value==expected else 'zero' if value==0 else 'other']+=1
        comparisons.append(dict(offset_adjustment=adjustment,counts=dict(counts)))
    post=dict(schema='ps5lab-globe-post-entry-contract-v1',execution_attempts=1,additional_execution_performed=False,
        entry_stack_consumer=dict(rip=FRONTIER,read_size=4,operand='RBP+4',unknown_sony_argument=True,executed=False),
        relocations=dict(total=len(contract['relocations']),outside_declared_loads=len(bad),first_target=bad[0]['target'],
            maximum_target=max(x['target'] for x in bad),last_load_end=max(s['vaddr']+s['memsz'] for s in loads),
            target_write_end=max(x['target'] for x in bad)+8,all_types=dict(Counter(x['type'] for x in bad)),
            no_header_repair_or_size_extension=True),
        kdata=dict(sha256=ksha,candidate_slide=slide,comparisons=comparisons,
            interpretation='Only two arithmetic alignment hypotheses. Neither is an authenticated cold-boot map. No bytes recovered, copied into the kernel, decrypted or patched.'),
        remaining_prerequisites=['Original loader argument meanings and values at RSP+4/RSP+8',
            'Original low-memory metadata at 0x9bf4c, 0x9bf54 and 0x9b6f4',
            'Authoritative segment/relocation layout and original physical mapping',
            'Original CPU/platform contract or coherent checkpoint'],
        boot_feasibility='NO-GO for authentic initialization with the current evidence')
    assert sha256(kdata)==ksha and sha256(KERNEL)==EXPECTED
    write_json(OUT/'post-experiment-contract.json',post)
    validation=dict(schema='ps5lab-globe-entry-validation-v1',one_qemu_process=True,
        four_debugger_steps_with_source_bytes_and_architectural_effects=True,no_rsp_memory_or_register_writes=True,
        all_kernel_load_bytes_unchanged=True,all_observed_page_mappings_verified=len(mapping),
        synthetic_permissions_verified=True,unknown_argument_and_low_metadata_unmapped=True,
        loader_rebuild_identical=True,timeout_not_reached=True,original_inputs_unchanged=True,
        static_relocation_research_resumed=True,additional_guest_execution=False)
    write_json(OUT/'validation.json',validation)
    print(json.dumps(validation,indent=2))


if __name__=='__main__':main()
