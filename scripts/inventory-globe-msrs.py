"""Offline whole-executable MSR inventory and observed CPUID audit. No QEMU."""
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
import gzip
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL, EXPECTED
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.msr_inventory import (scan_executable, Flow, Value, REGS,
    assigned_region, msr_record, row)
from ps5lab.debugextn import cpuid_contract

OUT = ROOT/'evidence/globe700-cpu-contract'
RELATED = {0x1d9, *range(0x1db,0x1df), 0xc000010e, 0xc000010f,
           *range(0xc0000110,0xc0000118), *range(0xc0010300,0xc0010320)}


def initial():
    return {r:Value.unknown('entry:'+r) for r in REGS}


def local_state(flow, context):
    """Supplement CFG gaps with a labeled straight-line suffix, never call it reachability."""
    before=context['before']
    begin=0
    for n,r in enumerate(before):
        if r['mnemonic'].startswith(('j','loop')) or r['mnemonic'] in ('ret','iretq','ud2'):
            begin=n+1
    state=initial()
    for r in before[begin:]:
        i=flow.instruction(r['rip'])
        state=flow.transfer(i,state)
    return state, before[begin:]


def main():
    OUT.mkdir(parents=True,exist_ok=True)
    assert sha256(KERNEL)==EXPECTED
    data=KERNEL.read_bytes()
    contract=inspect_elf64(KERNEL)
    loads=[s for s in contract['program_headers'] if s['type']==1]
    scan=scan_executable(data,loads)
    # These assembly entries were established by the native handler audit;
    # neither has a compiler frame prologue. Preserve the reason explicitly.
    for at in (0xffffffff804551f0,0xffffffff80455630):
        scan['roots'].setdefault(at,'audited-assembly-return-or-syscall-entry')
    flow=Flow(data,loads,[r['target'] for r in contract['relocations']])
    roots=sorted(scan['roots'])
    end=max(s['vaddr']+s['filesz'] for s in loads if s['flags']&1)
    regions={assigned_region(roots,a,end) for a in scan['sites']}
    analyses={}
    for start,stop in sorted(regions):
        analyses[start]=flow.analyze(start,stop)
    records=[]
    for at,context in sorted(scan['sites'].items()):
        start,stop=assigned_region(roots,at,end)
        analysis=analyses[start]
        state=analysis['states'].get(at)
        if state is None:
            state,suffix=local_state(flow,context)
            method='local-straight-line-suffix; entry reachability unproven'
        else:
            suffix=[]
            method='inferred-region CFG may-analysis; branch feasibility unproven'
        i=flow.instruction(at)
        record=msr_record(i,state)
        record.update(region_start=start,region_end=stop,region_anchor=scan['roots'][start],
            symbol_authenticated=False,method=method,context=context,
            local_suffix_rips=[r['rip'] for r in suffix],cfg_escapes=analysis['escapes'],
            preceding_cpuid_in_region=[row(j) for a,j in analysis['instructions'].items()
                                       if a<at and j.mnemonic=='cpuid'],
            condition_context=[row(j) for a,j in sorted(analysis['instructions'].items())
                if a<at and (j.mnemonic.startswith('j') or j.mnemonic in ('test','cmp','bt'))][-32:],
            hardware_semantics_inferred=False)
        indices=record['index']['constants']
        record['related']=None if indices is None else bool(set(indices)&RELATED)
        records.append(record)
    # Instantiate direct call sites into simple MSR helpers. Values are observed
    # at a call in its own CFG, not guessed from literals close to RDMSR.
    helper_regions={r['region_start'] for r in records if r['index']['constants'] is None}
    helper_calls=[]
    for call in scan['calls']:
        if call['target'] not in helper_regions:
            continue
        start,stop=assigned_region(roots,call['rip'],end)
        if start not in analyses:
            analyses[start]=flow.analyze(start,stop)
        state=analyses[start]['states'].get(call['rip'])
        if state is None:
            helper_calls.append(dict(**call,status='caller CFG does not reach call; unresolved'))
            continue
        hstart,hstop=assigned_region(roots,call['target'],end)
        result=flow.analyze(hstart,hstop,state)
        accesses=[msr_record(i,result['states'][a]) for a,i in result['instructions'].items()
                  if i.mnemonic in ('rdmsr','wrmsr')]
        helper_calls.append(dict(**call,status='may-analysis with caller arguments',accesses=accesses,
                                 cfg_escapes=result['escapes']))
    counts=Counter()
    for r in records:
        for index in r['index']['constants'] or []:
            counts[f'{index:08x}:{r["operation"]}']+=1
    inventory=dict(schema='globe700-msr-inventory-v1',kernel_sha256=EXPECTED,
        scope='All file-backed executable PT_LOAD bytes; Capstone linear scan plus conservative local CFG and direct helper-call analysis',
        completeness='Every raw opcode byte sequence accounted for. Not a proof of all executable paths or absence of indirect/dynamic MSR accesses.',
        segment_scan=scan['segments'],raw_opcode_candidates=len(scan['raw']),
        linear_msr_sites=len(records),inferred_regions=len(regions),
        constant_index_sites=sum(r['index']['constants'] is not None for r in records),
        unresolved_index_sites=sum(r['index']['constants'] is None for r in records),
        index_operation_counts=dict(sorted(counts.items())),
        sites=records,helper_calls=helper_calls,direct_contract_references=scan['references'],
        frame_flag_candidates=scan['frame_flag_candidates'],
        nonboundary_candidates=[r for r in scan['raw'].values() if r['classification']!='instruction-boundary'],
        limitations=['No authenticated symbols or section headers in this ELF',
            'Function regions inferred from frame patterns, assembly diagnostic frames and direct call targets',
            'Unresolved indirect jumps, runtime writable tables, stack spills and indirect calls remain explicit',
            'Both conditional successors are explored; finite sets are possible values, not guaranteed values',
            'RDMSR outputs are unknown; no private reset or writable masks assigned'])
    write_json(OUT/'msr-inventory.json',inventory)
    with (OUT/'msr-sites.csv').open('w',newline='',encoding='utf-8') as f:
        writer=csv.writer(f)
        writer.writerow(('rip','operation','index_may_set','function_region','index_sources','write_value_may_set','method'))
        for r in records:
            fmt=lambda v:'unknown' if v is None else '|'.join(f'{x:x}' for x in v)
            writer.writerow((f'{r["rip"]:016x}',r['operation'],fmt(r['index']['constants']),
                f'{r["region_start"]:016x}','|'.join(r['index']['sources']),
                '' if r['write_value'] is None else fmt(r['write_value']['constants']),r['method']))
    # Preserve original opcodes for all relevant accesses and every unresolved
    # index. The full inventory retains surrounding operands/consumers.
    selected=[r for r in records if r['related'] or r['related'] is None]
    text=[]
    for r in selected:
        text.append(f"\nSITE {r['rip']:016x} region {r['region_start']:016x} index {r['index']} {r['method']}")
        for j in [*r['context']['before'],r,*r['context']['after']]:
            text.append(f"{j['rip']:016x}: {j['bytes_hex']:24} {j['mnemonic']} {j['operands']}")
    (OUT/'relevant-and-unresolved-disassembly.txt').write_text('\n'.join(text)+'\n',encoding='utf-8')
    runtime_audit(records)
    write_json(OUT/'summary.json',{k:v for k,v in inventory.items() if k not in
        ('sites','helper_calls','nonboundary_candidates','index_operation_counts')})
    print(json.dumps(dict(raw=inventory['raw_opcode_candidates'],sites=len(records),
        known=inventory['constant_index_sites'],unknown=inventory['unresolved_index_sites'],
        related=len([r for r in records if r['related']]),helper_call_sites=len(helper_calls))))


def runtime_audit(records):
    path=ROOT/'evidence/globe700-lbr/execution/report.json.gz'
    runtime=json.loads(gzip.decompress(path.read_bytes()))
    cpuid=[]
    msrs=[]
    for category,key in (('initialization','steps'),('first-handler','handler_steps'),('nested-handler','nested_handler_steps')):
        for step in runtime[key]:
            if step['mnemonic']=='cpuid':
                before,after=step['before'],step['after']
                cpuid.append(dict(category=category,rip=step['rip'],leaf=before['rax']&0xffffffff,
                    subleaf=before['rcx']&0xffffffff,cr4=before['cr4'],
                    **{k:after['r'+k[1:]]&0xffffffff for k in ('eax','ebx','ecx','edx')}))
            if step['mnemonic'] in ('rdmsr','wrmsr'):
                msrs.append(dict(category=category,rip=step['rip'],operation=step['mnemonic'],
                    msr=step['before']['rcx']&0xffffffff,retired=step['retired']))
    profile_path=ROOT/'evidence/globe700-lbr/profiles/cpuid-hypervisor-profile.json'
    profile=json.loads(profile_path.read_text())
    rows={(r['leaf'],r['subleaf']):r for r in profile['rows']}
    checks=[]
    for r in cpuid:
        # Subleaf-ignoring leaves may have ECX left at a preceding output;
        # the exhaustive probe records 0..15. Compare subleaf 0 only for
        # these explicitly subleaf-independent inputs.
        assert r['leaf'] in (0,1,5,7,0x40000000,0x80000000,0x80000001,0x80000007,0x80000008)
        p=rows[(r['leaf'],r['subleaf'] if r['leaf']==7 else 0)]
        assert all(r[k]==p[k] for k in ('eax','ebx','ecx','edx'))
        checks.append(dict(rip=r['rip'],leaf=r['leaf'],matches_probe_subleaf_zero=True))
    count=dict(initialization=runtime['verified_instruction_count'],
        first_handler=runtime['handler_verified_instruction_count'],
        nested_handler=runtime['nested_handler_verified_instruction_count'])
    assert count==dict(initialization=15806,first_handler=18,nested_handler=18)
    write_json(OUT/'cpu-profile-audit.json',dict(schema='globe700-cpu-profile-audit-v1',
        source_report=str(path.relative_to(ROOT)),source_report_sha256=sha256(path),
        profile_sha256=sha256(profile_path),qemu_sha256=runtime['qemu_sha256'],
        probe_launch=json.loads((profile_path.parent/'cpuid-hypervisor-launch.json').read_text()),
        sony_launch=json.loads((ROOT/'evidence/globe700-lbr/run-archives'/Path(runtime['run_dir']).name/'launch.json').read_text()),
        measured=cpuid_contract(profile),original_sony_cpuid=cpuid,probe_comparison=checks,
        original_retired_msr_accesses=msrs,retired_instructions=count,total_retired=sum(count.values()),
        new_sony_execution=False,main_init_returned=False,sony_userspace=False,
        distinctions=['1184 records are the exhaustive authored probe, not 1184 original Sony CPUID instructions',
            'Original Sony CPUID inputs and outputs are separately extracted from verified RSP trace',
            'Out-of-range 80000022 aliases basic maximum leaf D in this QEMU source; not a feature advertisement',
            'OSXSAVE in CPUID.1 depends on runtime CR4; recorded Sony CR4 is preserved']))


if __name__=='__main__':
    main()
