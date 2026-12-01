"""Recover the original flag-16 filter, independently simulate it, plan SYSINIT.

Read-only analysis. No original callback or Sony guest is executed.
"""
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json,tool
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff_probe import decoder
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.elf_relocations import DeclaredRelocationImage
from ps5lab.sysinit_plan import descriptor_membership,initial_plan,dispatcher_cursor_globals
from ps5lab.sysinit_oracle import evaluate
from ps5lab.sony_sysinit import native_sort,parse_sysinit

OUT=ROOT/'evidence/globe700-entry-research'
ENTRY=0xffffffff80cc30f0


def main():
    from capstone.x86 import X86_OP_MEM,X86_REG_RIP
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);raw=KERNEL.read_bytes();loads=[s for s in c['program_headers'] if s['type']==1]
    image=DeclaredRelocationImage(c,raw,scope='declared-only-analysis');md=decoder()
    def ins(at):return next(md.disasm(image.read(at,15),at,count=1))
    def item(i):return dict(rip=i.address,bytes_hex=i.bytes.hex(),assembly=i.mnemonic+' '+i.op_str)
    def reference(i):
        op=next(o for o in i.operands if o.type==X86_OP_MEM)
        assert op.mem.base==X86_REG_RIP
        return (i.address+i.size+op.mem.disp)&((1<<64)-1)
    cursor_globals,cursor_instructions=dispatcher_cursor_globals(ins)
    assert list(cursor_globals.values())==[0xffffffff83e440a0,0xffffffff83e44098,0xffffffff83e44088,0xffffffff83e44090]
    # Exact call-site arguments and the flag tests establish the restricted path.
    for at,expected in ((0xffffffff8074c0d4,'ba28000000'),(0xffffffff8074c0d9,'bf10000000'),
                        (0xffffffff8074c0de,'e80d705700'),(0xffffffff80cc30f4,'40f6c703'),
                        (0xffffffff80cc32ca,'40f6c704'),(0xffffffff80cc32d0,'40f6c708'),
                        (0xffffffff80cc32da,'40f6c710')):
        assert ins(at).bytes.hex()==expected
    selector_address=reference(ins(0xffffffff80cc3407));selector=struct.unpack('<I',image.read(selector_address,4))[0]
    selector_segment=next(s for s in loads if s['vaddr']<=selector_address< s['vaddr']+s['filesz'])
    assert selector_address==0xffffffff8185b308 and selector==3 and selector_segment['permissions']=='R--'
    table=reference(ins(0xffffffff80cc3418))
    targets=[table+n for n in struct.unpack('<5i',image.read(table,20))]
    assert targets==[0xffffffff80cc3428,0xffffffff80cc378a,0xffffffff80cc37de,0xffffffff80cc3848,0xffffffff80cc38de]
    ranges={};evidence=[]
    for value,start in enumerate(targets,1):
        instructions=[];at=start;bounds=[];pending=None
        for _ in range(90):
            i=ins(at);instructions.append(item(i));at+=i.size
            if i.mnemonic=='cmp' and i.op_str.startswith(('rsi,','rcx,')):
                global_=reference(i);bound=struct.unpack('<Q',image.read(global_,8))[0]
                owner=next(s for s in loads if s['vaddr']<=global_ and global_+8<=s['vaddr']+s['filesz'])
                if i.op_str.startswith('rsi,'):pending=(global_,bound,i.address)
                else:
                    assert pending is not None and ins(at).mnemonic=='jbe' and ins(at).operands[0].imm&((1<<64)-1)==0xffffffff80cc3142
                    bounds.append(dict(lower_global=pending[0],upper_global=global_,lower=pending[1],upper=bound,
                        lower_compare=pending[2],upper_compare=i.address,
                        globals_segment_permissions=owner['permissions'],
                        runtime_snapshot_required_before_dispatch=bool(owner['flags']&2)));pending=None
            if i.mnemonic=='jmp':
                assert i.operands[0].imm&((1<<64)-1)==0xffffffff80cc32e4;break
        else:raise AssertionError('Unbounded flag16 branch')
        assert pending is None and len(bounds)==[2,3,4,6,2][value-1]
        ranges[value]=[(r['lower'],r['upper']) for r in bounds]
        evidence.append(dict(selector=value,entry=start,bounds=bounds,instructions=instructions))
    rows=json.loads((ROOT/'evidence/globe700-boot-prerequisites/sysinit.json').read_text())['entries']
    plan=initial_plan(rows,selector,ranges);assert plan['complete']
    assert len(plan['retained_ordinals'])==1261 and len(plan['callbacks'])==1260
    capture=json.loads((ROOT/'evidence/globe700-sony-msr/execution/report.json').read_text())
    segment=next(s for s in capture['handoff']['plan']['segment_mapping']['segments'] if s['index']==4)
    snapshot_path=Path(capture['run_dir'])/'after-4.bin';snapshot=snapshot_path.read_bytes()
    snapshot_hash=next(s['sha256'] for s in capture['after_segments'] if s['index']==4)
    assert hashlib.sha256(snapshot).hexdigest()==snapshot_hash
    def captured_read(at,n):
        if segment['link_vaddr']<=at<segment['link_vaddr']+segment['memory_bytes']:
            off=at-segment['link_vaddr']
            if off+n>len(snapshot):raise ValueError('Uncaptured BSS is not inferred as zero')
            return snapshot[off:off+n]
        return image.read(at,n)
    snapshot_ranges={k:[(struct.unpack('<Q',captured_read(r['lower_global'],8))[0],
        struct.unpack('<Q',captured_read(r['upper_global'],8))[0]) for r in e['bounds']]
        for k,e in enumerate(evidence,1)}
    assert snapshot_ranges==ranges
    executable=lambda at:any(s['flags']&1 and s['vaddr']<=at<s['vaddr']+s['filesz'] for s in loads)
    captured_rows=parse_sysinit(captured_read,executable,0xffffffff81941f48,0xffffffff819451a0)
    captured_plan=initial_plan(captured_rows,selector,snapshot_ranges)
    assert captured_plan['callbacks']==plan['callbacks']
    # A distinct byte-decoding interpreter follows the actual original branches.
    oracle=[]
    for row in rows:
        result=evaluate(image.read,ENTRY,row['descriptor'],40)
        expected=descriptor_membership(row['descriptor'],40,selector,ranges)
        assert bool(result['value'])==expected
        oracle.append(dict(ordinal=row['ordinal'],result=result['value'],simulated_steps=result['simulated_steps']))
    unfiltered=[r['ordinal'] for r in native_sort(rows) if r['subsystem']>=2]
    filtered=[r['ordinal'] for r in plan['callbacks']]
    positions={n:i for i,n in enumerate(unfiltered)}
    changed=[dict(ordinal=n,unfiltered_index=positions[n],filtered_index=i) for i,n in enumerate(filtered) if positions[n]!=i]
    create_init=next(r for r in rows if r['resolved_function']==0xffffffff8074d1e0)
    create_position=filtered.index(create_init['ordinal'])
    # Differential fixtures change one variable at a time in a private reader.
    lower,upper=ranges[selector][0];experiments=[]
    cases=[('known complete record',lower,40,selector),('start just outside range',lower-1,40,selector),
        ('last complete record',upper-40,40,selector),('record crosses bound',upper-39,40,selector),
        ('invalid selector',lower,40,0)]
    for question,address,size,choice in cases:
        def reader(at,n):
            base=image.read(at,n)
            if at==selector_address and n==4:return struct.pack('<I',choice)
            return base
        result=evaluate(reader,ENTRY,address,size)
        expected=descriptor_membership(address,size,choice,ranges);assert bool(result['value'])==expected
        experiments.append(dict(question=question,address=address,size=size,selector=choice,
            predicted=expected,observed_host_oracle=bool(result['value']),native_execution=False,
            limitation='Private offline inputs only; selector0 contradicts immutable original selector3 and is not an admissible Sony boot state'))
    # Independent objdump instruction boundaries for the full bounded routine.
    build=ROOT/'build/sysinit-plan';build.mkdir(parents=True,exist_ok=True)
    start=ENTRY;end=0xffffffff80cc3a84;offset=file_offset(loads,start,end-start);code=raw[offset:offset+end-start]
    path=build/'predicate.bin';path.write_bytes(code)
    objdump=tool('objdump',[])
    text=subprocess.check_output([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',f'--adjust-vma={start}',str(path)]).decode()
    (OUT/'predicate-objdump.txt').write_text(text)
    decoded={int(m[1],16):''.join(m[2].split()) for m in re.finditer(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)',text,re.M)}
    for i in md.disasm(code,start):assert decoded[i.address]==i.bytes.hex()
    write_json(OUT/'sysinit-filter.json',dict(schema='original-globe-flag16-filter-v1',kernel_sha256=EXPECTED,
        original_entry=ENTRY,caller=0xffffffff8074c0de,arguments=dict(edi=16,edx=40,rsi='descriptor'),
        selector=dict(address=selector_address,value=selector,permissions='R--',classification='original_artifact'),
        jump_table=table,branches=evidence,range_model=ranges,
        arithmetic='Unsigned 64-bit comparisons; end=(address+size) mod 2^64',
        capstone_objdump_agree=True,predicate_bytes_sha256=hashlib.sha256(code).hexdigest(),
        original_predicate_executed_in_guest=False,rea_private_project='entry-research-projects/globe700.gpr'))
    write_json(OUT/'sysinit-plan.json',dict(schema='original-globe-initial-sysinit-plan-v1',**plan,
        original_descriptor_count=len(rows),filtered_active_order_changes=changed,
        unfiltered_active_order_was_runtime_order=False,
        external_relocation_suffix_mapped=False,source_image_runtime_compatible=False,
        frontier_snapshot=dict(path=str(snapshot_path.relative_to(ROOT)),sha256=snapshot_hash,
            range_values_match=True,all_active_callbacks_and_order_match=True,
            native_dispatch_has_not_executed=True,recapture_before_dispatch_required=True),
        array_selection=dict(default_array=[0xffffffff81941f48,0xffffffff819451a0],
            **cursor_globals,
            original_cursor_load_instructions=cursor_instructions,
            source='Original walker 8074C07D/8074C089/8074C1AC/8074C1DC',
            bss_cursor_state_not_in_file_snapshot=True,default_array_selected_at_future_dispatch=None,
            must_validate_selected_set_before_using_this_plan=True),
        range_globals_are_writable=True,plan_is_conditional_on_supplied_range_snapshot=True,
        note='Declared-only relocated analysis image; RO selector plus writable initialized range globals. Recapture ranges before native dispatch. No callback executed'))
    write_json(OUT/'sysinit-oracle.json',dict(all_1611_agree=True,results=oracle,
        mode='Offline instruction interpretation, not native retirement',sony_boot_instruction_count_added=0))
    write_json(OUT/'differential-experiments.json',dict(profile='offline-sysinit-flag16-research-only',
        experiments=experiments,strict_or_prior_experimental_profile_modified=False,
        original_sony_guest_launched=False,sony_boot_instructions_added=0))
    graph=dict(schema='conditional-sysinit-readiness-graph-v1',nodes=[
        dict(id='main',label='Original main must return',executed=False,evidence='prior Sony capture'),
        dict(id='snapshot',label='Recapture ranges, cursor globals and selected descriptor set',executed=False,evidence='sysinit-plan.json'),
        dict(id='filter',label='EDI16/EDX40 membership filter',executed=False,evidence='sysinit-eligibility-expanded-rea.json'),
        dict(id='sort',label='Native unstable exchange sort',executed=False,evidence='../globe700-boot-prerequisites/sysinit-walker.txt'),
        dict(id='callbacks',label='1260 active callbacks in supplied snapshot',executed=False,evidence='sysinit-plan.json'),
        dict(id='create_init',label='Original create_init callback; not userspace execution',executed=False,
            ordinal=create_init['ordinal'],zero_based_active_plan_position=create_position,
            function=0xffffffff8074d1e0,thunk=create_init['function'],evidence='../globe700-boot-prerequisites/postcpu-dependencies.json'),
        dict(id='dynamic',label='Pending-set replacement requires refilter/resort',executed=False,evidence='../globe700-boot-prerequisites/sysinit-walker.txt'),
        dict(id='userspace',label='VM/process/rootfs/ELF loader and supported hardware still required',executed=False,evidence='../globe700-boot-prerequisites/postcpu-dependencies.json')],
        edges=[['main','snapshot'],['snapshot','filter'],['filter','sort'],['sort','callbacks'],
               ['callbacks','create_init'],['callbacks','dynamic'],['dynamic','filter'],['create_init','userspace']],
        no_semantic_dependency_claim_between_individual_callbacks=True,original_initialization_completed=False)
    write_json(OUT/'sysinit-readiness-graph.json',graph)
    (OUT/'sysinit-readiness-graph.mmd').write_text('flowchart LR\n'+
        '\n'.join(f'  {n["id"]}["{n["label"]}"]' for n in graph['nodes'])+'\n'+
        '\n'.join(f'  {a} --> {b}' for a,b in graph['edges'])+'\n')
    lines=['# Conditional SYSINIT plan','',
        f'Original flag-16 filter retains 1261/1611 descriptors and 1260 active callbacks.',
        f'Filtering before native exchange sort changes {len(changed)} active positions versus the old unfiltered plan.',
        f'create_init descriptor ordinal {create_init["ordinal"]}: active plan index {create_position} (zero based).','',
        'The independent instruction oracle agrees for all 1611 original descriptors.',
        'Frontier snapshot SHA-256 confirms the same ranges and active schedule as the initial declared-data model.',
        'Range globals are writable. This is a supplied-snapshot plan, not a promise about future dispatch.',
        'BSS current/pending cursor globals are not in the file snapshot; verify which array is selected before using this default-array plan.',
        'Native main has not returned; no SYSINIT callback has executed in this iteration.',
        'Pending dynamic set replacement requires filtering and sorting again.','',
        '| Lower | Upper |','|---|---|']
    lines.extend(f'| {lower:016X} | {upper:016X} |' for lower,upper in ranges[selector])
    (OUT/'sysinit-plan.md').write_text('\n'.join(lines)+'\n')
    print(json.dumps(dict(retained=len(plan['retained_ordinals']),rejected=len(plan['rejected_ordinals']),
        active_callbacks=len(plan['callbacks']),active_order_positions_changed=len(changed),
        independent_oracle_matches=len(oracle),new_sony_execution=False)))


if __name__=='__main__':main()
