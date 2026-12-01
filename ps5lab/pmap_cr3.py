"""Observe an original native CR3 write; never repair its paging contract."""
import struct

from .early_paging import PhysicalCapture,canonical
from .globe_entry_probe import TABLES
from .paging_harness import diagnose
from .mpbs_lab import observe_final_fault
from .x86_effects import Dependency


def observe_dependency(remote,session,before,insn,dependency,system,memory,tables):
    if before['rip']!=0xffffffff80aa44ac or dependency.get('reason')!='new-page-table-root-contract':
        return observe_final_fault(remote,session,before,insn,dependency,system,memory,tables)
    if insn.bytes.hex()!='0f22da':raise ValueError('Unexpected original CR3 write bytes')
    root=before['rdx'];owner=next((r for r in memory.pmap_regions if r['pa']<=root and root+4096<=r['pa']+r['size']),None)
    if owner is None or root%4096:raise ValueError('Native root has no owned aligned physical backing')
    regions=[(r['pa'],bytes(b)) for r,b in zip(memory.pmap_regions,memory.buffers)]
    candidate=dict(before,cr3=root)
    requests=[('next_code',before['rip']+insn.size,'execute'),('stack',before['rsp']-8,'write'),
              ('gs',before['gs_base'],'read'),('idt',system['idt_base'],'read'),('gdt',system['gdt_base'],'read'),
              ('pf_handler',0xffffffff804b6410,'execute')]
    walks={name:diagnose(regions,candidate,40,at,8,access=access) for name,at,access in requests}
    capture=PhysicalCapture(regions);root_bytes=capture.read(root,4096)
    indices=[n for n,(entry,) in enumerate(struct.iter_unpack('<Q',root_bytes)) if entry&1]
    aliases=[]
    expected=diagnose([(TABLES,tables)],before,40,before['rip'],1,access='execute')['parts'][0]['walk']['physical_address']
    for index in indices:
        va=(index<<39)|(before['rip']&((1<<39)-1))
        if va&(1<<47):va|=((1<<64)-1)^((1<<48)-1)
        result=diagnose(regions,candidate,40,va,1,access='execute')
        w=result['parts'][0]['walk']
        if result['allowed'] and w['physical_address']==expected:aliases.append(dict(virtual=va,physical=expected,pml4_index=index))
    # One real instruction, with debugger observation before the next fetch.
    packet=remote.command('s');after=remote.architectural_registers()
    if not packet.startswith(('T05','S05')):raise ValueError('Unexpected native CR3 stop')
    for name,value in before.items():
        expected_value=root if name=='cr3' else before['rip']+insn.size if name=='rip' else value
        if after[name]!=expected_value:raise ValueError('Unexpected CR3 register effect: '+name)
    return dict(stop_reason='native-cr3-retired-next-fetch-unmapped',final_registers=after,verified_extra_instructions=1,
        dependency=dict(rip=after['rip'],reason='native-root-missing-current-kernel-window',cr3=root,
                        walk=walks['next_code'],architectural_exception_executed=False),
        native_cr3_transition=dict(before=before,after=after,bytes_hex=insn.bytes.hex(),stop_packet=packet,
            root_owner=owner,required_walks=walks,present_pml4_indices=indices,kernel_physical_alias_candidates=aliases,
            instruction_retired=True,next_instruction_executed=False,synthetic_aliases_added=False))
