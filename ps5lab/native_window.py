"""Bounded original integer windows, preflighted before native QEMU execution."""
import copy
from .memory_fork import fork_native_memory
from .globe_handoff_probe import decoder,instruction
from .native_cr3_lab import check_access,record_access,physical_regions
from .pmap_batch import native_batch_stack,VM_FREE_START,VM_PAGE_INIT_START,SYSINIT_SORT_START,INVLPG_LOOPS
from .early_paging import PhysicalCapture,inventory
from .x86_effects import predict,Dependency


def window_stack(memory,before):
    try:return native_batch_stack(memory,before),True
    except (ValueError,Dependency):pass
    # Before the reserved SYSINIT stack is selected, Sony uses its original
    # writable ELF backing. Its complete pre/postimage is already checked.
    segment=next((s for s in memory.plan['segment_mapping']['segments'] if 'W' in s['permissions']
        and 'X' not in s['permissions'] and s['link_vaddr']<=before['rsp']<s['link_vaddr']+s['memory_bytes']),None)
    if segment is None:raise Dependency('native-window-unowned-stack')
    start=max((before['rsp']&-4096)-32768,(segment['link_vaddr']+4095)&-4096)
    end=min((before['rsp']&-4096)+32768,(segment['link_vaddr']+segment['memory_bytes'])&-4096)
    if not start<before['rsp']<end:raise Dependency('native-window-stack-boundary')
    physical=segment['staging_physical']+start-segment['link_vaddr']
    for at in range(start,end,4096):
        walk=check_access(memory,before,at,4096,'write')
        if any(p['walk']['physical_address']!=physical+p['walk']['virtual_address']-start for p in walk['parts']):
            raise Dependency('native-window-elf-stack-mapping')
    return dict(va=start,pa=physical,size=end-start,ownership_added=False,mapping_added=False),False


def model_native_window(memory,before,system,limit=4096):
    if not (memory.plan.get('native_window_batches') and getattr(memory,'active_cr3',False)
            and not before['cs']&3 and not before['eflags']&0x10300):return None
    if before['rip'] in getattr(memory,'native_window_skip',set()):return None
    # Cold initialization code is cheaper to verify through RSP. Attempt a
    # native window only after this entry has actually recurred, rather than
    # cloning RAM and inventorying page tables for every first-time instruction.
    if not hasattr(memory,'native_window_visits'):memory.native_window_visits={}
    visits=memory.native_window_visits
    visits[before['rip']]=visits.get(before['rip'],0)+1
    if visits[before['rip']]<3:return None
    from .pmap_lab import BIOS_MAP_CALLS,BIOS_MAP_RETURNS,VM_BOOT_MAPS,VM_BOOT_RETURNS
    barriers={VM_FREE_START,VM_PAGE_INIT_START,SYSINIT_SORT_START,*INVLPG_LOOPS,
        0xffffffff80aa44ac,0xffffffff8074c060,0xffffffff8074c1a0,0xffffffff8074c1a2,0xffffffff8074c23a,
        0xffffffff80bcedae,0xffffffff80bcaad8,0xffffffff80a9b20c,
        0xffffffff80dc24df,0xffffffff80dc24fc,0xffffffff8050b6f0,
        *BIOS_MAP_CALLS,*VM_BOOT_MAPS}
    return_barriers={0xffffffff8074c1a2,0xffffffff80bcedb3,0xffffffff80bca015,
                     *BIOS_MAP_RETURNS,*VM_BOOT_RETURNS}
    if before['rip'] in barriers:return None
    try:stack,separate_stack=window_stack(memory,before)
    except (ValueError,Dependency):return None
    model=fork_native_memory(memory);state=dict(before);md=decoder();code={};pages={};dirty=set();accessed=set();physical_views={}
    census=inventory(PhysicalCapture(physical_regions(model)).read,
        dict(before,cr4=before['cr4']&~((1<<20)|(1<<21))),40)
    tables=set(census['table_pages'])
    def access(at,size,kind):
        if not 0<size<=4096 or not 0<=at<at+size<=1<<64:raise Dependency('native-window-access-bound')
        for page in range(at&-4096,((at+size-1)&-4096)+4096,4096):
            key=(page,kind)
            if key in accessed:continue
            model.check(page,4096,kind=='write')
            if kind=='write':
                owner=model.region(page,4096)
                elf=any(s['flags']&2 and not s['flags']&1 and s['vaddr']<=page and page+4096<=s['vaddr']+s['memsz'] for s in model.loads)
                if not (owner and not owner[0].get('readonly') or elf or stack['va']<=page<stack['va']+stack['size']):
                    raise Dependency('native-window-write-owner',address=page)
            walk=check_access(model,state,page,4096,kind)
            for part in walk['parts']:
                physical=part['walk']['physical_address']
                if kind=='write' and physical in tables:raise Dependency('native-window-page-table-write')
                if kind!='execute' and physical_views.setdefault(physical,page)!=page:
                    raise Dependency('native-window-physical-alias')
            record_access(model,walk,kind);accessed.add(key)
    def chunks(at,size):
        while size:
            page=at&-4096;amount=min(size,4096-(at-page))
            if page not in pages:pages[page]=bytearray(model.read(page,4096))
            yield page,at-page,amount
            at+=amount;size-=amount
    def read(at,size):
        access(at,size,'read')
        return b''.join(pages[p][o:o+n] for p,o,n in chunks(at,size))
    count=0
    forbidden={'cpuid','rdtsc','rdtscp','rdmsr','wrmsr','vmmcall','hlt','sti','cli','iretq','retfq','in','out','syscall','sysretq'}
    controls=('cr0','cr2','cr3','cr4','cr8','efer','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base')
    while count<limit:
        pc=state['rip']
        if pc in barriers:break
        try:
            model.native_access_state=state
            if pc not in code:
                code[pc]=instruction(md,model.loads,model.data,pc);access(pc,code[pc].size,'execute')
            i=code[pc]
            if i.mnemonic in forbidden or i.mnemonic.startswith('rep '):break
            effect=predict(i,state,read,system_state=system)
            if effect.get('system_effects') and any(e['kind']!='native-invlpg' for e in effect['system_effects']):break
            if any(effect['after'].get(k)!=before.get(k) for k in controls) or effect['after']['eflags']&0x10300:break
            if (effect['after']['eflags']^before['eflags'])&0x40000:break
            if effect['after']['rip'] in return_barriers:break
            if not any(s['flags']&1 and s['vaddr']<=effect['after']['rip']<s['vaddr']+s['filesz'] for s in model.loads):break
            for write in effect['writes']:access(write['address'],len(bytes.fromhex(write['bytes_hex'])),'write')
            for write in effect['writes']:
                raw=bytes.fromhex(write['bytes_hex']);offset=0
                for page,start,n in chunks(write['address'],len(raw)):
                    pages[page][start:start+n]=raw[offset:offset+n];dirty.add(page);offset+=n
            state=effect['after'];count+=1
        except (ValueError,Dependency):break
    if count<min(256,limit):
        memory.native_window_rejection=dict(rip=before['rip'],predicted_events=count)
        if not hasattr(memory,'native_window_skip'):memory.native_window_skip=set()
        memory.native_window_skip.add(before['rip'])
        return None
    for page in sorted(dirty):model.write(page,bytes(pages[page]))
    return dict(memory=model,after=state,events=count,
        code=[dict(rip=i.address,bytes_hex=i.bytes.hex()) for i in code.values()],
        kind='native-integer-window',target=state['rip'],budgeted=True,
        **(dict(stack=stack) if separate_stack else {}))
