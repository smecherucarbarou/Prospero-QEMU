"""Recover post-CPU calls and Sony's SYSINIT data ABI without executing code."""
from collections import Counter,defaultdict
import csv
import gzip
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.elf_relocations import DeclaredRelocationImage
from ps5lab.sony_sysinit import parse_sysinit,native_sort
from ps5lab.msr_inventory import Flow,row
from ps5lab.harness import ROOT,sha256,write_json,tool

OUT=ROOT/'evidence/globe700-boot-prerequisites'
BUILD=ROOT/'build/globe-boot-prerequisites'
MASK=(1<<64)-1


def main():
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    assert sha256(KERNEL)==EXPECTED
    OUT.mkdir(parents=True,exist_ok=True);BUILD.mkdir(parents=True,exist_ok=True)
    c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();loads=[s for s in c['program_headers'] if s['type']==1]
    flow=Flow(data,loads);image=DeclaredRelocationImage(c,data,scope='declared-only-analysis')
    def rawread(at,size):
        s=next((s for s in loads if s['vaddr']<=at and at+size<=s['vaddr']+s['memsz']),None)
        if s is None:raise ValueError('Undeclared original data read')
        offset=at-s['vaddr'];n=max(0,min(size,s['filesz']-offset))
        return data[s['offset']+offset:s['offset']+offset+n]+bytes(size-n)
    executable=lambda at:any(s['flags']&1 and s['vaddr']<=at<s['vaddr']+s['filesz'] for s in loads)
    def lea(at):
        i=flow.instruction(at);assert i.mnemonic=='lea' and i.op_str.startswith(('r13,','rax,'))
        return i.address+i.size+i.operands[1].mem.disp
    start,end=lea(0xffffffff8074c09a),lea(0xffffffff8074c0a1)
    assert (start,end)==(0xffffffff81941f48,0xffffffff819451a0)
    raw=parse_sysinit(rawread,executable,start,end,strict=False)
    rows=parse_sysinit(image.read,executable,start,end)
    changed=[b['ordinal'] for a,b in zip(raw,rows) if a!=b]
    assert len(rows)==1611 and len(changed)==350
    # The restored callbacks belong to subsystem0 descriptors. They are skipped
    # by the current dispatcher; do not claim 350 active boot tasks repaired.
    assert all(rows[n]['subsystem']==0 for n in changed)
    before_invalid=sum(not r['callback_valid'] and not r['native_subsystem_skip'] for r in raw)
    assert before_invalid==0
    names={}
    header=ROOT/'research/globe700-boot-public/freebsd-kernel.h'
    for name,number in re.findall(r'(SI_SUB_\w+)\s*=\s*(0x[0-9a-fA-F]+)',header.read_text()):
        names[int(number,16)]=name
    def resolve(at):
        chain=[]
        for _ in range(6):
            if not executable(at):break
            i=flow.instruction(at)
            if i.mnemonic!='jmp' or not i.op_str.startswith('0x'):break
            next_=int(i.op_str,16);chain.append(row(i));at=next_
        return at,chain
    for r in rows:
        r['public_comparison_phase']=names.get(r['subsystem'])
        r['phase_name_is_inference']=True
        r['resolved_function'],r['jump_thunks']=resolve(r['function'])
    sorted_rows=native_sort(rows)
    assert all((a['subsystem'],a['order'])<=(b['subsystem'],b['order']) for a,b in zip(sorted_rows,sorted_rows[1:]))
    ranks={r['ordinal']:n for n,r in enumerate(sorted_rows)}
    for r in rows:r['unfiltered_native_sort_rank']=ranks[r['ordinal']]
    scan=scan_code(data,loads,{r['resolved_function'] for r in rows})
    write_json(OUT/'code-references.json',scan)
    refs=defaultdict(list)
    for r in scan['boot_string_references']:refs[r['inferred_function']].append(r)
    for r in rows:r['local_boot_strings']=refs[r['resolved_function']]
    write_json(OUT/'sysinit.json',dict(schema='globe700-original-sysinit-static-v1',start=start,end=end,
        descriptor_bytes_consumed=40,primary_function_offset=8,primary_argument_offset=16,
        alternate_function_offset=24,alternate_argument_offset=32,
        pointer_entries=len(rows),native_subsystem_skip_count=sum(r['native_subsystem_skip'] for r in rows),
        unfiltered_non_dummy_candidates=sum(not r['native_subsystem_skip'] for r in rows),
        raw_active_invalid_callbacks=before_invalid,relocation_changed_descriptors=changed,
        changed_descriptors_all_skipped_subsystem_zero=True,
        native_eligibility_function=0xffffffff80cc30f0,native_eligibility_executed=False,
        native_eligibility_arguments=dict(edi=16,edx=40,rsi='descriptor pointer'),
        sort='Native pairwise exchange loops; not assumed stable',
        subsystem_counts=dict(Counter(str(r['subsystem']) for r in rows)),entries=rows,
        no_native_subsystem_execution_claimed=True))
    with (OUT/'sysinit.csv').open('w',newline='',encoding='utf-8') as f:
        writer=csv.writer(f);writer.writerow(('ordinal','descriptor','subsystem','order','callback_kind','function','resolved_function','argument','comparison_phase','native_skip','sort_rank'))
        for r in rows:writer.writerow((r['ordinal'],f"{r['descriptor']:016x}",f"{r['subsystem']:08x}",f"{r['order']:08x}",
            r['callback_kind'],f"{r['function']:016x}",f"{r['resolved_function']:016x}",f"{r['argument']:016x}",
            r['public_comparison_phase'],r['native_subsystem_skip'],r['unfiltered_native_sort_rank']))
    post=[]
    for i in decode(flow,0xffffffff80bc9b38,0xffffffff80bc9d8d):
        if i.mnemonic=='call':post.append(dict(**row(i),target=int(i.op_str,16) if i.op_str.startswith('0x') else None,
            runtime_executed=False,precondition='original CPU initialization returned'))
    windows=[('postcpu-main-tail',0xffffffff80bc9b38,0xffffffff80bc9dd0),
        ('next-cache-init',0xffffffff80a19e40,0xffffffff80a19ea5),
        ('physical-memory-builder',0xffffffff80bc9dd0,0xffffffff80bcac70),
        ('sysinit-walker',0xffffffff8074c060,0xffffffff8074c23f),
        ('native-sysinit-eligibility',0xffffffff80cc30f0,0xffffffff80cc3450),
        ('pmap-bootstrap-prefix',0xffffffff80aa3480,0xffffffff80aa367f)]
    independent=[]
    for name,a,b in windows:independent.append(save_window(flow,data,loads,name,a,b))
    first_process=first_userspace(flow,data,loads)
    pointer_i=flow.instruction(0xffffffff80bc9e1e)
    pointer_global=pointer_i.address+pointer_i.size+pointer_i.operands[1].mem.disp
    pointer=struct.unpack('<Q',image.read(pointer_global,8))[0]
    jump=flow.instruction(pointer)
    assert pointer==0xffffffff804b6f60 and jump.mnemonic=='jmp' and jump.op_str=='0xffffffff80bc73d0'
    kd=(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin').read_bytes()
    kd_offset=pointer_global-0xffffffff80e70000-4096
    kd_pointer=struct.unpack_from('<Q',kd,kd_offset)[0]
    assert kd_pointer==pointer+0x13c60000
    cfi_lea=flow.instruction(0xffffffff80bc9e25)
    cfi_base=cfi_lea.address+cfi_lea.size+cfi_lea.operands[1].mem.disp
    cfi_delta=(pointer-cfi_base)&MASK
    cfi_rotated=((cfi_delta>>3)|(cfi_delta<<61))&MASK
    assert cfi_rotated<=0x40
    independent.append(save_window(flow,data,loads,'native-memory-map-adapter',0xffffffff80bc73d0,0xffffffff80bc74de))
    write_json(OUT/'postcpu-dependencies.json',dict(schema='globe700-postcpu-dependencies-v1',
        original_main=0xffffffff80bc9030,blocked_call_rip=0xffffffff80bc9b33,blocked_function=0xffffffff80a19c30,
        native_continuation=0xffffffff80bc9b38,original_normal_return=0xffffffff80bc9d8c,
        next_calls=post,next_function_cache_configuration_inference=0xffffffff80a19e40,
        physical_memory_call=dict(call_rip=0xffffffff80bc9bf7,function=0xffffffff80bc9dd0,
            required=['B: declared data relocation consistency','C: preload EFI metadata and free physical limit',
                'D: original platform memory callbacks and page-table behavior'],
            first_indirect_memory_callback=dict(load_rip=pointer_i.address,global_address=pointer_global,
                static_relocated_value=pointer,resolved_native_target=0xffffffff80bc73d0,
                kdata_pointer=kd_pointer,kdata_file_offset=kd_offset,
                kdata_normalized_pointer_matches_elf=True,
                static_cfi_base=cfi_base,static_cfi_rotate_result=cfi_rotated,static_cfi_upper_bound=0x40,
                native_metadata_tags=[0x9004,0x9001],efi_precedes_smap=True,
                guard_rips=[0xffffffff80bc9e25,0xffffffff80bc9e4a],call_rip=0xffffffff80bc9e65),
            nested_pmap_call=dict(call_rip=0xffffffff80bca010,function=0xffffffff80aa3480,
                role='pmap bootstrap is an inference from source comparison and original page-table/global writes')),
        sysinit=dict(entry=0xffffffff8074c060,entry_call_rip=0xffffffff804502a7,entries=1611,
            non_dummy_unfiltered_candidates=1260,caller_requires_main_return=True),
        independent_windows=independent,
        classes=dict(A='requires genuine CPU initialization return',B='relocation and data image',
            C='loader metadata/owned memory',D='device/platform emulation',E='filesystem/system image'),
        phases=phase_groups(rows),first_userspace=first_process,
        main_init_returned=False,sony_userspace=False,new_sony_execution=False))
    (OUT/'postcpu-dependencies.mmd').write_text(GRAPH,encoding='utf-8')
    print(json.dumps(dict(sysinit_entries=1611,non_dummy_candidates=1260,relocated_dummy_descriptors=350,
        active_callback_failures_fixed=0,postcpu_direct_call_sites=len(post),external_code_references=len(scan['external_region_references']),
        sony_instructions_executed=0)))


def decode(flow,a,b):
    result=[]
    while a<b:
        i=flow.instruction(a)
        if i is None:raise ValueError('Original code did not decode')
        result.append(i);a+=i.size
    return result


def save_window(flow,data,loads,name,a,b):
    off=file_offset(loads,a,b-a);p=BUILD/(name+'.bin');p.write_bytes(data[off:off+b-a])
    objdump=tool('objdump',[])
    run=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',f'--adjust-vma={a}',str(p)],capture_output=True,check=True,timeout=20)
    lines=run.stdout.decode().splitlines();parsed={}
    for line in lines:
        match=re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)',line)
        if match:parsed[int(match[1],16)]=bytes.fromhex(match[2]).hex()
    instructions=decode(flow,a,b)
    for i in instructions:
        if i.address+i.size<=b:assert parsed.get(i.address)==i.bytes.hex(),hex(i.address)
    (OUT/(name+'.txt')).write_text('\n'.join(f'{i.address:016x}: {i.bytes.hex():24} {i.mnemonic} {i.op_str}' for i in instructions)+'\n',encoding='utf-8')
    return dict(name=name,start=a,end=b,sha256=sha256(p),instructions=len(instructions),
        independent_objdump_opcode_boundaries=True,objdump_sha256=sha256(objdump))


def scan_code(data,loads,callback_entries):
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.skipdata=True;strings={}
    terms=('SceSysCore','init_path','start_init','cannot fork init','no init','vfs.root.mountfrom',
           'Failed to allocate application memory','pmap_bootstrap','vm_page','clock','sched','init_main.c')
    for m in re.finditer(rb'[\x20-\x7e]{6,}',data):
        text=m.group().decode()
        if not any(term in text for term in terms):continue
        s=next((s for s in loads if s['offset']<=m.start()<s['offset']+s['filesz']),None)
        if s:strings[s['vaddr']+m.start()-s['offset']]=text[:240]
    external=[];references=[];records=0;getter_calls=[]
    for s in loads:
        if not s['flags']&1:continue
        current=s['vaddr'];buf=data[s['offset']:s['offset']+s['filesz']]
        for at,size,m,operands in md.disasm_lite(buf,s['vaddr']):
            records+=1
            if at in callback_entries or buf[at-s['vaddr']:at-s['vaddr']+4]==b'\x55\x48\x89\xe5':current=at
            match=re.search(r'\[rip ([+-]) (0x[0-9a-f]+)\]',operands)
            target=(at+size+(1 if match[1]=='+' else -1)*int(match[2],16))&MASK if match else None
            r=dict(rip=at,mnemonic=m,operands=operands,target=target,inferred_function=current,symbol_authenticated=False)
            if target in strings:references.append(dict(**r,text=strings[target]))
            if target is not None and 0xffffffff846d9bf8<=target<0xffffffff84754000:external.append(r)
            if m=='call' and operands=='0xffffffff80bccc10':getter_calls.append(r)
    return dict(linear_instructions=records,boot_string_references=references,
        external_region_references=external,end_getter_callers=getter_calls,
        scope='RIP-relative operands and direct getter calls; indirect pointers and computed addresses not excluded',
        identified_strings=[dict(address=a,text=t) for a,t in sorted(strings.items())])


def phase_groups(rows):
    groups=[('VM',0x1000000,['A','B','C']),('KMEM',0x1800000,['A','B','C']),
        ('RUN_QUEUE',0x2400000,['A','B','C']),('CREATE_INIT',0x2500000,['A','B','C']),
        ('INTR',0x2800000,['A','B','D']),('DRIVERS',0x3100000,['A','B','D']),
        ('CONFIGURE',0x3800000,['A','B','D']),('VFS',0x4000000,['A','B','C','E']),
        ('CLOCKS',0x4800000,['A','B','D']),('EXEC',0x7400000,['A','B','E']),
        ('ROOT_CONF',0xb000000,['A','B','D','E']),('KTHREAD_INIT',0xe000000,['A','B','C','D','E'])]
    return [dict(public_comparison_name=name,subsystem=value,inferred_name=True,required_classes=needed,
        candidates=[dict(descriptor=r['descriptor'],function=r['function'],resolved_function=r['resolved_function'],
            callback_kind=r['callback_kind'],order=r['order']) for r in rows if r['subsystem']==value],
        initialized=False,eligibility_filter_not_executed=True) for name,value,needed in groups]


def first_userspace(flow,data,loads):
    paths=[]
    for at in (0xffffffff8074d41a,0xffffffff8074d695,0xffffffff8074d5d7,0xffffffff8074d5eb):
        i=flow.instruction(at);assert i.mnemonic=='lea'
        target=i.address+i.size+i.operands[1].mem.disp
        offset=file_offset(loads,target,1);raw=data[offset:offset+1024].split(b'\0')[0]
        paths.append(dict(producer_rip=at,string_address=target,value=raw.decode('ascii')))
    assert [p['value'] for p in paths]==['/mini-syscore-cronos.elf','/mini-syscore.elf:/orbis-itf-204.elf',
        '/first_img_writer.elf',':/orbis_diag.elf']
    expected={'mini-syscore-cronos.elf','mini-syscore.elf','orbis-itf-204.elf','first_img_writer.elf','orbis_diag.elf','scesyscore.elf'}
    found=[];count=0
    for p in KERNEL.parent.rglob('*'):
        if not p.is_file():continue
        count+=1
        if p.name.lower() in expected:
            found.append(dict(path=p.relative_to(KERNEL.parent).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)))
    setter=flow.instruction(0xffffffff8074d34f)
    thunk=setter.address+setter.size+setter.operands[1].mem.disp
    jump=flow.instruction(thunk);assert jump.mnemonic=='jmp' and jump.op_str=='0xffffffff8074d3e0'
    inputs=[dict(**row(flow.instruction(a)),role=role) for a,role in
        ((0xffffffff8074d35c,'call receiving thread and original init-entry thunk; fork-handler role inferred'),
         (0xffffffff8074d6cc,'getenv-style init_path lookup; result is conditionally copied'),
         (0xffffffff8074d773,'root-mount call; corroborated by vfs.root.mountfrom references in callee'))]
    # Include the complete init function up to the next compiler prologue.
    start=0xffffffff8074d3e0;offset=file_offset(loads,start,1)
    next_offset=data.find(b'\x55\x48\x89\xe5',offset+4,offset+0x2000)
    assert next_offset>offset
    end=start+next_offset-offset
    windows=[save_window(flow,data,loads,'create-init-candidate',0xffffffff8074d1e0,start),
             save_window(flow,data,loads,'start-init-candidate',start,end)]
    result=dict(create_init_sysinit_function=0xffffffff8074d1e0,original_start_init=0xffffffff8074d3e0,
        original_registered_thunk=thunk,observed_code_roles=inputs,path_construction_inputs=paths,
        path_selection='conditional native platform/mode checks; authentic branch not determined',
        native_init_path_override_supported=True,current_environment_is_explicitly_empty=True,
        extracted_file_count=count,matching_extracted_inputs=found,
        missing_default_basenames=sorted(expected-{Path(p['path']).name.lower() for p in found}),
        no_claim_about_encrypted_or_unparsed_images=True,userspace_boot_dependency_resolved=False,
        independent_windows=windows,executed=False)
    write_json(OUT/'first-userspace.json',result)
    return result


GRAPH='''flowchart TD
  C["C: preload EFI, PFNs, owned memory"] --> M
  B["B: RELATIVE data and SYSINIT ABI"] --> S
  A["A: CPU init blocked at private WRMSR"] --> K["80BC9B38: cache configuration"]
  K --> T["TSS and standard syscall MSRs"]
  T --> M["80BC9BF7: physical-memory builder"]
  M --> P["80BCA010: page-table bootstrap candidate"]
  P --> R["Main init normal return; not observed"]
  R --> S["8074C060: SYSINIT filter and sort"]
  S --> V["VM, KMEM, run queues, init-process candidates"]
  S --> D["Interrupt, timer and device candidates"]
  H["D: platform MMIO / interrupts / storage"] --> D
  D --> F["Root mount and executable loading candidates"]
  V --> F
  E["E: coherent filesystem / Sony system image"] --> F
  F --> U["First genuine Sony userspace process; not reached"]
'''


if __name__=='__main__':main()
