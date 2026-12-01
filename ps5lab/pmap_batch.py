"""Opt-in native pmap batches: QEMU icount events, endpoint/RAM observations.

Batch counts are instrumented, never per-instruction RSP verification.
The metadata loop is calibrated against the saved fully stepped loop.
"""
import gzip
import copy
import hashlib
import json
from pathlib import Path
import re
import struct

from .debugextn import interrupt_gate
from .harness import ROOT,sha256,write_json
from .memory_fork import fork_native_memory

BATCHES={0xffffffff80aa37a0:0xffffffff80aa37b2,
         0xffffffff80aa37b6:0xffffffff80aa448f}
SCAN_START=0xffffffff80bca5c0
SCAN_END=0xffffffff80bca530
SYSINIT_SORT_START=0xffffffff8074c112
SYSINIT_SORT_END=0xffffffff8074c174
VM_PAGE_INIT_START=0xffffffff80d346f0
VM_PAGE_INIT_END=0xffffffff80d34710
VM_PAGE_INIT_CODE=bytes.fromhex('488b0d499a8f03486bd07848c1e0204801d848c1f820c64411680b4939c477e0')
VM_PAGE_ARRAY=VM_PAGE_INIT_START+7+int.from_bytes(VM_PAGE_INIT_CODE[3:7],'little',signed=True)
VM_FREE_START=0xffffffff80d34a30
VM_FREE_END=0xffffffff80d34a46
VM_FREE_CODE=bytes.fromhex('4889de31ffe8f6feadff4881c3004000004c39fb72ea')
VM_FREE_MAX_PREFLIGHT_PAGES=128
INVLPG_LOOPS={0xffffffff80aa5340:('rax',0xffffffff80aa534e),
              0xffffffff80aa5360:('rcx',0xffffffff80aa536f)}


def model_native_invlpg(memory,before,system):
    """Execute every original invalidation; closed form only predicts its endpoint."""
    from .globe_handoff_probe import decoder,instruction
    from .native_cr3_lab import check_access,record_access
    from .x86_effects import predict
    if not (memory.plan.get('native_invlpg_batch') and getattr(memory,'active_cr3',False)
            and before['rip'] in INVLPG_LOOPS and before['cs']&3==0 and not before['eflags']&0x10300):return None
    register,end=INVLPG_LOOPS[before['rip']];start=before[register];limit=before['r15']
    if (start|limit)&4095 or not start<limit or (limit-start)//4096>0x100000:return None
    model=copy.deepcopy(memory);state=dict(before);md=decoder();at=before['rip'];code=[];instructions=[]
    while at<end:
        i=instruction(md,model.loads,model.data,at);instructions.append(i)
        walk=check_access(model,before,at,i.size,'execute');record_access(model,walk,'execute')
        code.append(dict(rip=at,bytes_hex=i.bytes.hex()));at+=i.size
    if [i.mnemonic for i in instructions]!=['invlpg','add','cmp','jb'] or at!=end:return None
    if instructions[1].op_str!=f'{register}, 0x1000' or instructions[2].op_str!=f'{register}, r15':return None
    if instructions[3].operands[0].imm&((1<<64)-1)!=before['rip']:return None
    state[register]=limit-4096
    for i in instructions[1:]:state=predict(i,state,lambda a,n:bytes(n),system_state=system)['after']
    if state['rip']!=end:return None
    return dict(memory=model,after=state,events=4*((limit-start)//4096),code=code,
                kind='native-invlpg-range',target=end)


def audit_free_page_tables(regions,state,raw,records):
    """Compare captured native buddy head orders with the live CR3 hierarchy."""
    from .early_paging import PhysicalCapture,inventory
    census=inventory(PhysicalCapture(regions).read,dict(state,cr4=state['cr4']&~((1<<20)|(1<<21))),40)
    if records<0 or records*0x78>len(raw):raise ValueError('Incomplete native VM records')
    conflicts=[];heads=0
    for index in range(records):
        offset=index*0x78;physical=struct.unpack_from('<Q',raw,offset+0x30)[0];order=raw[offset+0x68]
        if physical and not physical&0x3fff and order<=10:
            end=physical+(0x4000<<order)
            if end>1<<40 or physical%(0x4000<<order):continue
            heads+=1;overlap=[pa for pa in census['table_pages'] if physical<=pa<end]
            if overlap:conflicts.append(dict(record_index=index,physical=physical,end=end,order=order,active_table_pages=overlap))
    return dict(source='Captured original Sony VM record physical-address/order fields and current CR3 tables',
        active_table_pages=census['table_pages'],native_buddy_heads=heads,conflicts=conflicts,
        architectural_ownership_consistent=not conflicts,guest_fault_observed=False)


def native_batch_stack(memory,before):
    """Observe the existing, explicitly reserved native boot stack, no grant."""
    from .native_cr3_lab import physical_regions
    from .paging_harness import diagnose
    plan=memory.plan;va=plan['stack_va'];size=plan['stack_bytes']
    if (not plan.get('native_loader_allocation_continuity') or size<=0 or size>65536
            or (va|size)&4095 or not va<=before['rsp']<va+size):raise ValueError('Unsupported native batch stack')
    mapping=next((r for r in plan['mappings'] if r['va']==va and r['size']==size
                  and r['role']=='Stack bytes requested by original kernel constant'),None)
    if not mapping:raise ValueError('Native stack lacks its original mapping contract')
    pa=mapping['pa'];end=pa+size
    if (not any(r['start']<=pa and end<=r['end'] for r in plan['physical_reservations'])
            or any(r['pa']<end and pa<r['pa']+r['size'] for r in memory.pmap_regions)):
        raise ValueError('Native stack lacks an exclusive reserved extent')
    walks=[]
    for offset in range(0,size,4096):
        walk=diagnose(physical_regions(memory),before,40,va+offset,4096,access='write',supervisor_only=True)
        if not walk['allowed'] or any(p['walk']['physical_address']!=pa+p['walk']['virtual_address']-va
                or not p['walk']['effective_nx'] for p in walk['parts']):raise ValueError('Native stack backing/permissions differ')
        walks.append(walk)
    return dict(va=va,pa=pa,size=size,walks=walks,ownership_added=False,mapping_added=False)


def model_native_vm_freepages(memory,before,system,progress=None,*,max_pages=VM_FREE_MAX_PREFLIGHT_PAGES):
    """Preflight a bounded chunk of the unchanged native phys_avail loop."""
    from .globe_handoff_probe import decoder,instruction
    from .native_cr3_lab import check_access,record_access
    from .pmap_lab import PHYS_AVAIL
    from .x86_effects import Dependency,predict
    if type(max_pages) is not int or not 1<=max_pages<=VM_FREE_MAX_PREFLIGHT_PAGES:
        raise ValueError('Invalid native free-page chunk bound')
    if not (memory.plan.get('native_vm_freepages_batch') and memory.plan.get('native_vm_page_init_batch')
            and getattr(memory,'active_cr3',False) and before['rip']==VM_FREE_START):return None
    slot=before['r14']
    if before['cs']&3 or before['eflags']&0x10300 or before['r13']!=PHYS_AVAIL or slot&1 or not 0<=slot<32:return None
    raw=memory.read(PHYS_AVAIL+slot*8,16);lo,hi=struct.unpack('<QQ',raw)
    cursor=before['rbx']
    if before['r15']!=hi or (lo|hi|cursor)&0x3fff or not 0<lo<=cursor<hi<1<<40:return None
    remaining=(hi-cursor)//0x4000
    if (hi-lo)//0x4000>0x100000:return None
    pages=min(remaining,max_pages)
    chunk_end=cursor+pages*0x4000
    state=dict(before);md=decoder();decoded={};accesses=set();count=0
    pages_cached={};dirty_pages=set();physical_views={}
    try:
        from .early_paging import PhysicalCapture,inventory
        from .native_cr3_lab import physical_regions
        census=inventory(PhysicalCapture(physical_regions(memory)).read,
            dict(before,cr4=before['cr4']&~((1<<20)|(1<<21))),40)
        active=[pa for pa in census['table_pages'] if lo<=pa<hi]
        if active:raise Dependency('native-free-active-table-overlap',physical_range=[lo,hi],active_table_pages=active,guest_fault_observed=False)
        model=fork_native_memory(memory);stack=native_batch_stack(model,before)
        if model.read(VM_FREE_START,len(VM_FREE_CODE))!=VM_FREE_CODE:return None
        controls=('cr0','cr2','cr3','cr4','cr8','efer','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base')
        def access(at,size,kind):
            if size<=0 or at<0 or at+size>1<<64:raise Dependency('native-free-invalid-access')
            last=at+size-1
            for page in range(at&-4096,(last&-4096)+4096,4096):
                key=(page,kind)
                if key not in accesses:
                    # Cache only completely owned pages. Controls stay fixed,
                    # and no admitted write may change a translation table.
                    model.check(page,4096,kind=='write')
                    if kind=='write':
                        found=model.region(page,4096)
                        vm=found and found[0].get('owner')=='observed-native-vm-boot-selection' and not found[0].get('readonly')
                        elf=any(s['flags']&2 and not s['flags']&1 and s['vaddr']<=page and page+4096<=s['vaddr']+s['memsz'] for s in model.loads)
                        if not (vm or elf or stack['va']<=page and page+4096<=stack['va']+stack['size']):
                            raise Dependency('native-free-write-outside-contract',address=at)
                    walk=check_access(model,state,page,4096,kind);record_access(model,walk,kind);accesses.add(key)
                    if kind!='execute':
                        for part in walk['parts']:
                            physical=part['walk']['physical_address']
                            if physical_views.setdefault(physical,page)!=page:
                                raise Dependency('native-free-cached-physical-alias',address=page,physical=physical)
                    if kind=='write' and any(p['walk']['physical_address'] in census['table_pages'] for p in walk['parts']):
                        raise Dependency('native-free-write-to-active-table',address=at)
        def chunks(at,size):
            while size:
                page=at&-4096;n=min(size,4096-(at-page))
                if page not in pages_cached:pages_cached[page]=bytearray(model.read(page,4096))
                yield page,at-page,n
                at+=n;size-=n
        def read(at,size):
            access(at,size,'read')
            return b''.join(pages_cached[p][o:o+n] for p,o,n in chunks(at,size))
        boundaries=[]
        while not (state['rbx']==chunk_end and state['rip'] in (VM_FREE_START,VM_FREE_END)):
            if count>=min(80000000,max(1000000,pages*1024)):raise Dependency('native-free-model-event-bound')
            pc=state['rip']
            # Unlock's scheduler/turnstile/panic callees remain outside this
            # contract. Predict their branches, then fall back before QEMU runs.
            if not any(a<=pc<b for a,b in ((VM_FREE_START,VM_FREE_END),(0xffffffff80814930,0xffffffff80815300),
                    (0xffffffff80aa4960,0xffffffff80aa497d),(0xffffffff806e3120,0xffffffff806e3180),
                    (0xffffffff806e36a0,0xffffffff806e37ba))):
                raise Dependency('native-free-helper-outside-contract',rip=pc)
            model.native_access_state=state
            if pc not in decoded:
                decoded[pc]=instruction(md,model.loads,model.data,pc);access(pc,decoded[pc].size,'execute')
            i=decoded[pc]
            if i.mnemonic.startswith('rep '):raise Dependency('native-free-unexpected-repetition')
            effect=predict(i,state,read,system_state=system)
            if (effect.get('system_effects') or any(effect['after'].get(k)!=before.get(k) for k in controls)
                    or effect['after']['eflags']&0x10300 or (effect['after']['eflags']^before['eflags'])&0x40000):
                raise Dependency('native-free-unexpected-control-effect')
            for w in effect['writes']:
                at=w['address'];raw=bytes.fromhex(w['bytes_hex']);offset=0
                access(at,len(raw),'write')
                for page,start,n in chunks(at,len(raw)):
                    pages_cached[page][start:start+n]=raw[offset:offset+n];dirty_pages.add(page);offset+=n
            state=effect['after'];count+=1
            if state['rip'] in (VM_FREE_START,VM_FREE_END):
                expected=cursor+(len(boundaries)+1)*0x4000
                if (state['rbx']!=expected or state['rsp']!=before['rsp'] or state['rbp']!=before['rbp']
                        or state['r15']!=hi or state['r13']!=PHYS_AVAIL or state['r14']!=slot
                        or state['rip']!=(VM_FREE_END if expected==hi else VM_FREE_START)):
                    raise Dependency('native-free-invalid-chunk-boundary')
                boundaries.append(dict(after=dict(state),events=count))
            if progress and count%1000000==0:progress(count,state['rip'])
        if state['rsp']!=before['rsp'] or state['rbp']!=before['rbp'] or state['rbx']!=chunk_end or len(boundaries)!=pages:
            raise Dependency('native-free-unbalanced-call-endpoint')
        for page in sorted(dirty_pages):model.write(page,bytes(pages_cached[page]))
    except (Dependency,ValueError) as error:
        memory.vm_free_model_rejection=dict(rip=state['rip'],predicted_events=count,
            reason=getattr(error,'detail',str(error)),native_execution_credit=0)
        return None
    return dict(memory=model,after=state,events=count,code=[dict(rip=i.address,bytes_hex=i.bytes.hex()) for i in decoded.values()],
                kind='vm-free-pages',target=state['rip'],stack=stack,
                chunk=dict(first=cursor,end=chunk_end,range_start=lo,range_end=hi,pages=pages,
                           remaining_pages=remaining-pages),boundaries=boundaries)


def model_native_vm_pages(memory,before,system):
    """Bounded original VM page tagging loop; CPU events, not scalar credit."""
    from .globe_handoff_probe import decoder,instruction
    from .native_cr3_lab import check_access,record_access
    from .x86_effects import Dependency,arithmetic
    if not (memory.plan.get('native_vm_page_init_batch') and memory.plan.get('native_vm_boot_owner')
            and getattr(memory,'active_cr3',False) and before['rip']==VM_PAGE_INIT_START):return None
    count=before['r12'];index=before['rax']
    if before['cs']&3 or before['eflags']&0x10300 or before['rbx']!=1<<32 or not 0<=index<count<1<<31:return None
    model=copy.deepcopy(memory);model.native_access_state=before;md=decoder();code=[]
    def access(at,size,kind):
        model.check(at,size,kind=='write')
        walk=check_access(model,before,at,size,kind);record_access(model,walk,kind)
        return walk
    try:
        if model.read(VM_PAGE_INIT_START,32)!=VM_PAGE_INIT_CODE:return None
        at=VM_PAGE_INIT_START
        while at<VM_PAGE_INIT_END:
            i=instruction(md,model.loads,model.data,at);access(at,i.size,'execute')
            code.append(dict(rip=at,bytes_hex=i.bytes.hex()));at+=i.size
        access(VM_PAGE_ARRAY,8,'read');pointer=int.from_bytes(model.read(VM_PAGE_ARRAY,8),'little')
        found=model.region(pointer,count*0x78)
        if not found:return None
        region,buffer=found
        if (region.get('owner')!='observed-native-vm-boot-selection' or region.get('readonly')
                or pointer!=region['va'] or region['size']>64<<20):return None
        first=pointer+index*0x78+0x68;last=pointer+(count-1)*0x78+0x68
        at=first
        while at<=last:
            size=min(4096-(at&4095),last+1-at);walk=access(at,size,'write')
            for part in walk['parts']:
                w=part['walk']
                if not w['effective_nx'] or w['physical_address']!=region['pa']+w['virtual_address']-pointer:return None
            at+=size
        buffer[first-pointer:last-pointer+1:0x78]=b'\x0b'*(count-index)
        after=dict(before,rax=count,rcx=pointer,rdx=(count-1)*0x78,rip=VM_PAGE_INIT_END)
        arithmetic(after,'sub',count,count,64)
    except (Dependency,ValueError):return None
    return dict(memory=model,after=after,events=8*(count-index),code=code,
                kind='vm-page-initialization',target=VM_PAGE_INIT_END)


def sysinit_sort_effect(before,rows,compare):
    """Exact exchange-loop endpoint, including branch-dependent icount."""
    from .sony_sysinit import native_sort
    from .x86_effects import predict
    audit={};ordered=native_sort(rows,receipt=audit)
    left,right,ecx=audit['last'];end=before['rbx']
    state=dict(before,rax=end,r8=end,rdx=end,rdi=right['descriptor'],rsi=left['descriptor'],rcx=ecx,rip=compare.address)
    after=predict(compare,state,lambda a,n:bytes(n))['after'];after['rip']=SYSINIT_SORT_END
    return dict(after=after,ordered=ordered,**audit)


def model_native_sysinit_sort(memory,before,system):
    """One observed Sony ordering loop; QEMU still executes every instruction."""
    from .globe_handoff_probe import decoder,instruction
    from .native_cr3_lab import check_access,record_access
    from .sony_sysinit import parse_sysinit
    from .x86_effects import Dependency
    if not (memory.plan.get('native_sysinit_sort_batch') and memory.plan.get('native_loader_allocation_continuity')
            and getattr(memory,'active_cr3',False) and before['rip']==SYSINIT_SORT_START):return None
    start,end=before['r12'],before['rbx']
    if before.get('cs',0)&3 or before['eflags']&(0x100|0x200|0x10000):return None
    if start!=0xffffffff81941f48 or end%8 or not start+16<=end<=0xffffffff819451a0:return None
    model=copy.deepcopy(memory);model.native_access_state=before;md=decoder();accesses=set()
    def access(at,size,kind):
        key=(at,size,kind)
        if key not in accesses:
            result=check_access(model,before,at,size,kind);record_access(model,result,kind);accesses.add(key)
    def read(at,size):
        model.check(at,size);access(at,size,'read');return model.read(at,size)
    try:
        rows=parse_sysinit(read,lambda a:True,start,end,strict=False)
        for row in rows:
            ptr=row['descriptor']
            if ptr%8 or ptr<end and start<ptr+40:return None
            if not any(s['vaddr']<=ptr and ptr+40<=s['vaddr']+s['memsz'] for s in model.loads):return None
        code=[];at=SYSINIT_SORT_START;compare=None
        while at<SYSINIT_SORT_END:
            i=instruction(md,model.loads,model.data,at)
            if i.mnemonic in ('call','ret') or i.mnemonic.startswith('rep '):return None
            access(i.address,i.size,'execute');code.append(dict(rip=i.address,bytes_hex=i.bytes.hex()))
            if at==0xffffffff8074c123:compare=i
            at+=i.size
        if compare is None or at!=SYSINIT_SORT_END:return None
        effect=sysinit_sort_effect(before,rows,compare)
        for n in effect['written_positions']:
            at=start+n*8
            if not any(s['flags']&2 and s['vaddr']<=at and at+8<=s['vaddr']+s['memsz'] for s in model.loads):return None
            model.check(at,8,True);access(at,8,'write')
            model.write(at,effect['ordered'][n]['descriptor'].to_bytes(8,'little'))
    except (Dependency,ValueError):return None
    return dict(memory=model,after=effect['after'],events=effect['events'],code=code,
                kind='sysinit-ordering',target=SYSINIT_SORT_END)


def model_native_scan(memory,before,system):
    """Bounded replay of Sony's original 16-KiB availability scan, no RAM test.

    This predicts a batch endpoint, not independently retired instructions.
    Calls, CPU effects, unknown memory and writes outside ELF RAM fall back
    to scalar execution before any guest instruction is accelerated.
    """
    from .globe_handoff_probe import decoder,instruction
    from .native_cr3_lab import check_access,record_access
    from .x86_effects import Dependency,predict
    if not (memory.plan.get('native_init_scan_batch') and memory.plan.get('sony_tmr_hle_continue')
            and memory.plan.get('experimental_large_ram') and before['rip']==SCAN_START):return None
    if before['eflags']&(0x100|0x200|0x10000) or before['r15']%0x4000 or not before['r15']<before['r13']:return None
    if memory.read(before['rbp']-0x248,8)!=bytes(8):return None
    model=copy.deepcopy(memory);state=dict(before);md=decoder();decoded={};accesses=set();values={};count=0
    def access(at,size,kind):
        key=(at,size,kind)
        if key not in accesses:
            result=check_access(model,state,at,size,kind);record_access(model,result,kind);accesses.add(key)
    def read(at,size):
        if (at,size) not in values:
            model.check(at,size);access(at,size,'read');values[(at,size)]=model.read(at,size)
        return values[(at,size)]
    try:
        while state['rip']!=SCAN_END:
            if count>=20000000 or not SCAN_START<=state['rip']<0xffffffff80bca7ba:return None
            model.native_access_state=state
            if state['rip'] not in decoded:
                i=instruction(md,model.loads,model.data,state['rip'])
                access(i.address,i.size,'execute');decoded[i.address]=i
            i=decoded[state['rip']]
            if i.mnemonic in ('call','ret') or i.mnemonic.startswith('rep '):return None
            effect=predict(i,state,read,system_state=system)
            if effect.get('system_effects') or effect['after']['cr3']!=before['cr3']:return None
            for w in effect['writes']:
                at=w['address'];raw=bytes.fromhex(w['bytes_hex'])
                if not any(s['flags']&2 and s['vaddr']<=at and at+len(raw)<=s['vaddr']+s['memsz'] for s in model.loads):return None
                if model.region(at,len(raw)):return None
                model.check(at,len(raw),True);access(at,len(raw),'write');model.write(at,raw)
                for key in list(values):
                    if key[0]<at+len(raw) and at<key[0]+key[1]:del values[key]
            state=effect['after'];count+=1
    except Dependency:return None
    return dict(memory=model,after=state,events=count,code=[dict(rip=i.address,bytes_hex=i.bytes.hex()) for i in decoded.values()])


def difference(address,before,after):
    if len(before)!=len(after):raise ValueError('Physical image lengths differ')
    rows=[];start=None
    # Compare unchanged pages in C, and inspect individual bytes only on
    # changed pages. Preserve the original contiguous-run/4096-byte encoding.
    for base in range(0,len(before),4096):
        end=min(base+4096,len(before))
        if before[base:end]==after[base:end]:
            if start is not None:
                rows.append(dict(address=address+start,bytes_hex=after[start:base].hex()));start=None
            continue
        for n in range(base,end):
            equal=before[n]==after[n]
            if not equal and start is None:start=n
            if start is not None and (equal or n-start==4096):
                rows.append(dict(address=address+start,bytes_hex=after[start:n].hex()));start=n if not equal else None
    if start is not None:rows.append(dict(address=address+start,bytes_hex=after[start:].hex()))
    return rows


def expected_segment(segment,memory):
    start=segment['link_vaddr'];size=segment['memory_bytes'];raw=bytearray(size)
    raw[:segment['file_bytes']]=memory.data[segment['source_offset']:segment['source_offset']+segment['file_bytes']]
    for at,value in memory.changed.items():
        if start<=at<start+size:raw[at-start]=value
    return bytes(raw)


def calibration_reference():
    path=ROOT/'evidence/pmap-runtime-lab/metadata-02/D-native-metadata'
    proof=json.loads((path/'independent-verification.json').read_text())
    if not proof['passed']:raise ValueError('Metadata calibration RSP proof missing')
    r=json.loads(gzip.decompress((path/'report.json.gz').read_bytes()))
    first=next(n for n,s in enumerate(r['steps']) if s['rip']==0xffffffff80aa37a0)
    last=next(n for n,s in enumerate(r['steps'][first:],first) if s['after']['rip']==0xffffffff80aa37b2)
    steps=r['steps'][first:last+1]
    return dict(reference=str(path),reference_sha256=sha256(path/'report.json.gz'),
                before=steps[0]['before'],after=steps[-1]['after'],count=sum(s['retired'] for s in steps))


def execute_vm_free_chunk(remote,scan,endpoints):
    """Use native continue between loop boundaries, never inject guest state.

    Stepping the entry MOV while its breakpoint is removed avoids relying on
    debugger-specific breakpoint resume behavior. Every instruction, including
    that MOV, is counted only in the enclosing measured batch.
    """
    observations=[]
    for boundary in scan['boundaries']:
        if remote.command(f'z1,{VM_FREE_START:x},1')!='OK':
            raise ValueError('Native chunk breakpoint removal refused')
        step=remote.command('s')
        if not step.startswith(('T05','S05')):
            raise ValueError('Unexpected native chunk entry step')
        stepped=remote.architectural_registers()
        expected_entry=scan['entry'] if not observations else observations[-1]['after']
        expected_step=dict(expected_entry,rsi=expected_entry['rbx'],rip=VM_FREE_START+3)
        if stepped!=expected_step:
            raise ValueError('Native chunk entry MOV differs')
        if remote.command(f'Z1,{VM_FREE_START:x},1')!='OK':
            raise ValueError('Native chunk breakpoint refused')
        stop=remote.command('c');after=remote.architectural_registers()
        observations.append(dict(step_packet=step,stepped=stepped,stop_packet=stop,after=after))
        if not stop.startswith(('T05','S05')) or after['rip'] not in endpoints:
            raise ValueError('Unexpected native chunk stop')
        if after['rip'] not in (VM_FREE_START,VM_FREE_END):
            return stop,after,observations
        if after!=boundary['after']:
            raise ValueError('Native chunk loop boundary differs from preflight')
    return stop,after,observations


def observe_batch(remote,session,run,before,insn,system,memory):
    scan=model_native_scan(memory,before,system) if before['rip']==SCAN_START else None
    if before['rip']==SYSINIT_SORT_START:scan=model_native_sysinit_sort(memory,before,system)
    if before['rip']==VM_PAGE_INIT_START:scan=model_native_vm_pages(memory,before,system)
    if before['rip'] in INVLPG_LOOPS:scan=model_native_invlpg(memory,before,system)
    if before['rip']==VM_FREE_START:
        scan=model_native_vm_freepages(memory,before,system,progress=lambda n,pc:write_json(run/'vm-free-pages-model-progress.json',
            dict(predicted_events=n,rip=pc,qemu_execution_pending=True,native_execution_credit=0)))
        if scan is None and hasattr(memory,'vm_free_model_rejection'):
            path=run/f'vm-free-pages-model-rejection-{before["r14"]}.json'
            if not path.exists():write_json(path,memory.vm_free_model_rejection)
            reason=memory.vm_free_model_rejection['reason']
            if isinstance(reason,dict) and reason.get('reason')=='native-free-active-table-overlap':
                from .x86_effects import Dependency
                raise Dependency('native-free-active-table-overlap',**{k:v for k,v in reason.items() if k!='reason'})
    if scan is None and before['rip'] not in BATCHES and memory.plan.get('native_window_batches'):
        from .native_window import model_native_window
        scan=model_native_window(memory,before,system)
    if before['rip'] not in BATCHES and scan is None:return None
    if before['rip']==0xffffffff80aa37a0 and memory.plan.get('native_cr3_kernel_map_lab',{}).get('rsp_metadata'):
        return None
    target=scan.get('target',SCAN_END) if scan else BATCHES[before['rip']]
    sequence=getattr(memory,'native_batch_sequence',0);memory.native_batch_sequence=sequence+1
    stem=f'pmap-batch-{sequence:02d}'
    rw=[];prior=[];before_ad=[];after_ad=[];stack_image=None
    if scan and 'stack' in scan:
        from .pmap_lab import read_bulk_model
        stack=scan['stack'];path=run/f'{stem}-stack-before.bin'
        session.qmp('pmemsave',dict(val=stack['pa'],size=stack['size'],filename=str(path)))
        if path.read_bytes()!=read_bulk_model(memory,stack['va'],stack['size']):raise ValueError('Batch stack preimage differs')
        stack_image=dict(spec=stack,before=str(path),before_sha256=sha256(path))
    if scan:
        for item in scan['code']:
            if remote.memory(item['rip'],len(bytes.fromhex(item['bytes_hex']))).hex()!=item['bytes_hex']:
                raise ValueError('Native scan code differs from original ELF')
    for s in memory.plan['segment_mapping']['segments']:
        if 'W' not in s['permissions']:continue
        path=run/f'{stem}-rw-before-{s["index"]}.bin'
        session.qmp('pmemsave',{'val':s['staging_physical'],'size':s['memory_bytes'],'filename':str(path)})
        raw=path.read_bytes()
        if raw!=expected_segment(s,memory):raise ValueError('Batch original RW preimage differs')
        rw.append((s,path,raw))
    for region,buffer in zip(memory.pmap_regions,memory.buffers):
        path=run/f'{stem}-before-{region["name"]}.bin'
        session.qmp('pmemsave',{'val':region['pa'],'size':region['size'],'filename':str(path)})
        if scan:
            from .native_cr3_lab import reconcile_ad
            hardware=reconcile_ad(memory,region,path.read_bytes());before_ad.extend(hardware)
            predicted=scan['memory'].buffers[memory.pmap_regions.index(region)]
            for change in hardware:
                at=change['pa']-region['pa']
                if int.from_bytes(predicted[at:at+8],'little')!=change['before']:
                    raise ValueError('Preflight changed an active translation entry')
                predicted[at:at+8]=change['after'].to_bytes(8,'little')
        if sha256(path)!=hashlib.sha256(buffer).hexdigest():raise ValueError('Batch pmap preimage differs')
        prior.append(dict(path=str(path),sha256=sha256(path),pa=region['pa'],size=region['size']))
    # Stop before any native exception handler instruction, or at the explicit endpoint.
    gates=[]
    for vector in (6,13,14):
        at=system['idt_base']+16*vector;raw=remote.memory(at,16)
        gate=interrupt_gate(raw,vector,system['idt_limit']);gates.append(gate)
    budgeted=bool(scan and (scan.get('budgeted') or scan.get('kind')=='vm-free-pages' and memory.plan.get('native_budget_batches')))
    chunked=bool(scan and scan.get('kind')=='vm-free-pages' and target==VM_FREE_START and not budgeted)
    endpoints={target,*[g['target'] for g in gates]}
    if chunked:endpoints.add(VM_FREE_END)
    installed=endpoints-{target} if budgeted else endpoints
    for at in installed:
        if remote.command(f'Z1,{at:x},1')!='OK':raise ValueError('Native batch breakpoint refused')
    count_before=session.qmp('query-replay')['icount']
    execution_stops=None
    if budgeted:
        path='/machine/peripheral/native-budget'
        session.qmp('qom-set',dict(path=path,property='events',value=scan['events']))
        stop=remote.command('c');after=remote.architectural_registers()
        expired=session.qmp('qom-get',dict(path=path,property='expired'))
        session.qmp('qom-set',dict(path=path,property='events',value=0))
        if after['rip']==target and not expired:raise ValueError('Native budget stopped without its measured deadline')
    elif chunked:
        scan['entry']=before
        stop,after,execution_stops=execute_vm_free_chunk(remote,scan,endpoints)
    else:
        stop=remote.command('c');after=remote.architectural_registers()
    count_after=session.qmp('query-replay')['icount']
    for at in installed:remote.command(f'z1,{at:x},1')
    if not stop.startswith(('T05','S05')) or after['rip'] not in endpoints:raise ValueError('Unexpected native batch stop')
    if count_after<=count_before:raise ValueError('QEMU icount did not advance')
    if after['cr3']!=before['cr3']:raise ValueError('Batch crossed an unobserved CR3 transition')
    if scan and after['rip']==target:
        if after!=scan['after'] or count_after-count_before!=scan['events']:
            write_json(run/'native-batch-mismatch.json',dict(before=before,observed_after=after,
                predicted_after=scan['after'],observed_events=count_after-count_before,
                predicted_events=scan['events'],kind=scan.get('kind'),native_credit_granted=False))
            raise ValueError('Native scan endpoint/icount differs from original instruction semantics')
    calibration=None
    if before['rip']==0xffffffff80aa37a0:
        calibration=calibration_reference()
        if before!=calibration['before'] or after!=calibration['after'] or count_after-count_before!=calibration['count']:
            raise ValueError('icount metadata loop disagrees with independent RSP calibration')
    changes=[];images=[]
    for s,path,old in rw:
        after_path=run/f'{stem}-rw-after-{s["index"]}.bin'
        session.qmp('pmemsave',{'val':s['staging_physical'],'size':s['memory_bytes'],'filename':str(after_path)})
        raw=after_path.read_bytes()
        if scan and raw!=expected_segment(s,scan['memory']):raise ValueError('Native scan RAM differs from instruction replay')
        edits=difference(s['link_vaddr'],old,raw);changes+=edits
        for edit in edits:memory.write(edit['address'],bytes.fromhex(edit['bytes_hex']))
        images.append(dict(index=s['index'],before=str(path),after=str(after_path),before_sha256=sha256(path),after_sha256=sha256(after_path)))
    pmap_images=[]
    if stack_image:
        path=run/f'{stem}-stack-after.bin'
        session.qmp('pmemsave',dict(val=stack['pa'],size=stack['size'],filename=str(path)))
        if path.read_bytes()!=read_bulk_model(scan['memory'],stack['va'],stack['size']):raise ValueError('Batch stack postimage differs')
        edits=difference(stack['va'],Path(stack_image['before']).read_bytes(),path.read_bytes());changes+=edits
        for edit in edits:memory.write(edit['address'],bytes.fromhex(edit['bytes_hex']))
        stack_image.update(after=str(path),after_sha256=sha256(path))
    for region,buffer in zip(memory.pmap_regions,memory.buffers):
        path=run/f'{stem}-after-{region["name"]}.bin'
        session.qmp('pmemsave',{'val':region['pa'],'size':region['size'],'filename':str(path)})
        if scan:
            after_ad.extend(reconcile_ad(scan['memory'],region,path.read_bytes()))
        buffer[:]=path.read_bytes()
        pmap_images.append(dict(path=str(path),sha256=sha256(path),pa=region['pa'],size=region['size']))
    if scan:memory.cr3_access_entries=scan['memory'].cr3_access_entries
    fault=None
    if after['rip']!=target:
        gate=next(g for g in gates if g['target']==after['rip'])
        length=48 if gate['vector'] in (13,14) else 40
        frame=remote.memory(after['rsp'],length)
        words=struct.unpack('<'+'Q'*(length//8),frame)
        error,ip,cs,flags,sp,ss=words if length==48 else (None,*words)
        fault=dict(vector=gate['vector'],error_code=error,fault_rip=ip,cs=cs,saved_flags=flags,saved_rsp=sp,saved_ss=ss,
                   handler_rip=after['rip'],cr2=after['cr2'],frame_address=after['rsp'],frame_hex=frame.hex(),gate=gate,
                   original_instruction_hex=remote.memory(ip,15).hex(),handler_instructions_executed=0)
    result=dict(item=dict(rip=insn.address,bytes_hex=insn.bytes.hex(),mnemonic=insn.mnemonic,operands=insn.op_str,
        before=before,after=after,mode='native-pmap-batch',reads=[],writes_before=[],writes_after=changes,
        retired=False,rep_iterations=None,flags_mask=-1,icount_before=count_before,icount_after=count_after,
        instrumented_instruction_events=count_after-count_before,target=target,stop_packet=stop,
        calibration=calibration,rw_snapshots=images,pmap_before=prior,pmap_after=pmap_images,fault=fault,
        **(dict(stack_snapshot=stack_image) if stack_image else {}),
        **(dict(execution_stops=execution_stops) if execution_stops is not None else {}),
        **(dict(native_event_budget=scan['events']) if budgeted else {}),
        **(dict(scan_semantics=dict(events=scan['events'],after=scan['after'],code=scan['code'],
                                  **(dict(chunk=scan['chunk']) if 'chunk' in scan else {}),
                                  **(dict(kind=scan['kind']) if 'kind' in scan else {})),
                scan_before_ad=before_ad,scan_after_ad=after_ad) if scan else {}),
        verification_method='Instrumented QEMU icount; observed native endpoints and RAM deltas; not per-instruction effect verification'),
        state=after,stop=after['rip']!=target,
        dependency=None if fault is None else dict(reason='native-exception-during-batch',rip=fault['fault_rip'],
            handler_rip=after['rip'],address=after['cr2'],vector=fault['vector'],error_code=fault['error_code']))
    if memory.plan.get('compact_native_snapshots'):
        from .snapshot_store import compact_batch
        if not hasattr(memory,'native_snapshot_cache'):memory.native_snapshot_cache={}
        compact_batch(result['item'],run,memory.native_snapshot_cache)
    return result
