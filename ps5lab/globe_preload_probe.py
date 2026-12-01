"""Guest-specific preload preflight using the existing debugger effect checker."""
import bisect
import hashlib
import json
from pathlib import Path
import struct
import subprocess

from .efi_guest_map import parse_e820
from .elf_contract import inspect_elf64,file_offset
from .globe_entry_probe import KERNEL,EXPECTED,ENTRY,prepare as prepare_legacy,make_tables,walk
from .globe_handoff_probe import Memory,decoder,instruction
from .globe_handoff import low_page,add_low_mapping
from .globe_preload import prepare_preload,map_ranges
from .harness import ROOT,sha256,tool,write_json
from .paging_diagnostics import paging_features,validate_loader_paging
from .x86_effects import Dependency,predict

OUT=ROOT/'evidence/globe700-preload'


class PreloadMemory(Memory):
    def __init__(self,c,data,words,plan,payload):
        self.allocations=plan['mappings'];self.payload=payload;self.plan=plan
        self.pending=[]
        loads=[s for s in c['program_headers'] if s['type']==1]
        for r in c['relocations']:
            if not r['target_in_declared_load_memory']:continue
            try:at=file_offset(loads,r['target'],8)
            except ValueError:continue
            value=struct.unpack_from('<Q',data,at)[0]
            if value!=r['addend']&((1<<64)-1):self.pending.append(r['target'])
        self.pending.sort()
        super().__init__(c,data,words,plan)
        self.write(plan['module_va'],payload,initial=True)
    def check(self,at,size,write=False):
        if size<1 or size>65536:raise Dependency('unbounded-access',address=at,size=size)
        allocated=any(r['va']<=at and at+size<=r['va']+r['size'] for r in self.allocations)
        if not allocated:
            if size>4096:raise Dependency('large-access-outside-explicit-allocation',address=at,size=size)
            super().check(at,size,write)
        if not write and hasattr(self,'changed'):
            first=max(0,bisect.bisect_left(self.pending,at)-1)
            for target in self.pending[first:]:
                if target>=at+size:break
                if target+8>at and not all(a in self.changed for a in range(target,target+8)):
                    raise Dependency('unresolved-file-backed-relocation-read',address=at,size=size,relocation_target=target)


def prepare(*,profiles=None,qemu=None,output=None,audit_paging=False,reserve_native_cr3_arena=False):
    before,_,_,_,transition=prepare_legacy();c=inspect_elf64(KERNEL);data=KERNEL.read_bytes()
    profiles=Path(profiles) if profiles else OUT
    output=Path(output) if output else OUT
    profile=json.loads((profiles/'ram-report.json').read_text());mtree=(profiles/'ram-memory-tree.txt').read_text()
    if profile['qemu_sha256']!=sha256(qemu or ROOT/'build/qemu-display/qemu-system-x86_64.exe'):
        raise ValueError('RAM profile belongs to another QEMU')
    plan,payload=prepare_preload(c,data,profile,mtree,reserve_native_cr3_arena=reserve_native_cr3_arena)
    build=ROOT/('build/globe-preload-cr3-reserved' if reserve_native_cr3_arena else 'build/globe-preload');build.mkdir(parents=True,exist_ok=True)
    loader=build/'loader.bin';source=ROOT/'guest/sony/globe-entry-probe.asm';nasm=tool('nasm',[])
    result=subprocess.run([nasm,'-Werror','-f','bin','-DLAB_NATIVE_GDT_COMPAT=1',f'-DSTACK_TOP={plan["stack_top"]}','-DLAB_ARGUMENT_PFNS=1',
        f'-DLAB_MODULE_PFN={plan["module_pfn"]}',f'-DLAB_END_PFN={plan["end_pfn"]}',str(source),'-o',str(loader)],capture_output=True,timeout=15)
    (build/'build.log').write_bytes(result.stdout+result.stderr)
    if result.returncode:raise ValueError('NASM build failed')
    raw=loader.read_bytes();_,trap,idt,_=struct.unpack_from('<4Q',raw,32)
    tables,mapping=make_tables(plan['segment_mapping'],len(raw));tables,mapping=add_low_mapping(tables,mapping)
    tables,mapping=map_ranges(tables,mapping,plan['mappings'])
    if len(tables)>0x40000:raise ValueError('Tables exceed explicitly reserved capacity')
    assert not walk(tables,plan['old_unmapped_module_va'])['present']
    assert all(not walk(tables,at)['present'] for at in range(plan['quarantine_va_start'],plan['quarantine_va_end'],4096))
    cpuid=json.loads((profiles/'cpuid-hypervisor-profile.json').read_text())
    if cpuid['qemu_sha256']!=profile['qemu_sha256']:raise ValueError('CPUID profile identity differs')
    if audit_paging:
        e820_path=profiles/'ram-e820.bin'
        raw_e820=e820_path.read_bytes()
        e820=parse_e820(raw_e820)
        if hashlib.sha256(raw_e820).hexdigest()!=profile['e820_sha256'] or e820!=profile['e820']:
            raise ValueError('Captured E820 bytes disagree with the loader RAM profile')
        width,support_1g=paging_features(cpuid)
        controls=dict(cr0=transition['cr0'],cr3=transition['cr3'],cr4=transition['cr4'],
                      efer=transition['efer_expected_after_long_mode'])
        audit=validate_loader_paging(tables,plan,len(raw),controls,width,e820,
                                     generated_mapping=mapping,support_1g=support_1g)
        audit.update(schema='globe700-loader-paging-audit-v1',source='generated pre-entry page tables',
                     controls=controls,physical_bits=width,support_1g=support_1g,
                     table_sha256=hashlib.sha256(tables).hexdigest(),
                     loader_sha256=sha256(loader),qemu_sha256=profile['qemu_sha256'],
                     e820_sha256=profile['e820_sha256'])
        output.mkdir(parents=True,exist_ok=True)
        write_json(output/'paging-audit.json',audit)
    (build/'preload.bin').write_bytes(payload+bytes(4096-len(payload)))
    (build/'environment.bin').write_bytes(bytes(4096));(build/'tables.bin').write_bytes(tables)
    # Offline only: reach the next dependency before exposing it to the guest.
    historic=json.loads((ROOT/'evidence/globe700-prefix/report.json').read_text());state=dict(historic['entry_registers'])
    system=system_context(cpuid)
    state['rsp']=plan['stack_top'];memory=PreloadMemory(c,data,plan['words'],plan,payload);md=decoder();trace=[]
    for _ in range(20000):
        try:
            i=instruction(md,memory.loads,data,state['rip']);effect=predict(i,state,memory.read,system_state=system)
            for w in effect['writes']:memory.check(w['address'],len(bytes.fromhex(w['bytes_hex'])),True)
        except Dependency as exc:
            stop=dict(rip=state['rip'],**exc.detail);break
        for w in effect['writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        for change in effect.get('system_effects',[]):
            if change['kind'] in ('gdt','idt'):
                system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
        trace.append(dict(rip=i.address,mnemonic=i.mnemonic,bytes_hex=i.bytes.hex()));state=effect['after']
    else:raise ValueError('Offline path exceeded bound')
    handoff=dict(schema='globe700-preload-handoff-v1',plan=plan,words=plan['words'],segment_mapping=plan['segment_mapping'],
        low_fields=[dict(address=at,value=plan['words'][key],bytes=8) for at,key in zip((0x9bf4c,0x9bf54,0x9b6f4),('window_word','placement_component','physical_delta'))],
        fail_stop_idt=dict(handler=trap,base=idt),loader_sha256=sha256(loader),loader_start=struct.unpack_from('<I',raw,28)[0],
        preload_physical=plan['module_page'],preload_path=str(build/'preload.bin'),environment_path=str(build/'environment.bin'),
        fail_stop_selector=0x20,
        cpuid_profile_sha256=sha256(profiles/'cpuid-hypervisor-profile.json'),
        low_page_mapped_rw_nx=True,relocations_applied=False,original_kernel_changed=False,sony_metadata_replayed=False,
        scope='Guest-specific preload and observed E820-derived EFI map; original code/data untouched at staging. Unknown RELA reads and unmapped memory remain explicit stops.',
        modeled_instruction_count=len(trace),modeled_stop=stop,model_is_execution_evidence=False)
    output.mkdir(parents=True,exist_ok=True)
    write_json(output/'preload-plan.json',plan);write_json(output/'preflight.json',handoff)
    write_json(build/'model-path.json',dict(trace=trace,stop=stop,final_registers=state,execution_evidence=False))
    return before,loader,tables,mapping,handoff,c,data


def memory_factory(c,data,words,plan):
    payload=(ROOT/'build/globe-preload/preload.bin').read_bytes()[:plan['preload_bytes']]
    return PreloadMemory(c,data,words,plan,payload)


def system_context(profile=None):
    if profile is None:profile=json.loads((OUT/'cpuid-hypervisor-profile.json').read_text())
    return dict(_cpuid={(r['leaf'],r['subleaf']):(r['eax'],r['ebx'],r['ecx'],r['edx']) for r in profile['rows']},
                _cpuid_cr4=profile['measured_state']['cr4'],
                _cpuid_ignore_subleaf={0,1,0x40000000,0x40000001,*range(0x80000000,0x80000009),0x8000000a,0x8000001e,0x8000001f})
