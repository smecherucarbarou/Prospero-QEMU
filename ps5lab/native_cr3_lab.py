"""Explicit, default-off native CR3 extension. No instruction or register writes."""
import copy
import hashlib

from .early_paging import PhysicalCapture
from .globe_entry_probe import TABLES
from .paging_harness import PAGE, NativePagingExtension, diagnose
from .x86_effects import Dependency, predict

CR3_RIP=0xffffffff80aa44ac
NEXT_RIP=CR3_RIP+3
TMR_CONTINUATION=(0xffffffff80494140,0xffffffff804b1928)
TMR_GAP=(0x165e2000,0x165f0000)


def physical_regions(memory):
    return [(r['pa'],b) for r,b in zip(memory.pmap_regions,memory.buffers)]


def backing(memory,tables,state,va,access):
    page=va&-PAGE
    segment=next((s for s in memory.plan['segment_mapping']['segments']
                  if s['link_vaddr']<=page and page+PAGE<=s['link_vaddr']+((s['memory_bytes']+PAGE-1)&-PAGE)),None)
    if segment is None:raise Dependency('continuity-outside-original-kernel-load',address=va,access=access)
    writable='W' in segment['permissions'];executable='X' in segment['permissions']
    if access=='execute' and not executable or access=='write' and not writable:
        raise ValueError('Continuity access conflicts with original segment permissions')
    pa=segment['staging_physical']+page-segment['link_vaddr']
    w=diagnose([(TABLES,tables)],state,40,page,PAGE,access=access)
    if not w['allowed'] or w['parts'][0]['walk']['physical_address']!=pa:
        raise ValueError('Loader walk disagrees with original physical load placement')
    return dict(va=page,pa=pa,writable=writable,executable=executable,
                segment=segment['index'],role='original kernel '+segment['permissions'])


def tmr_code_pages(memory,tables,before):
    targets=TMR_CONTINUATION
    if memory.plan.get('sony_tmr_hle_continue'):
        targets += (0xffffffff806e44a0,0xffffffff80beeb40,0xffffffff806b4c30,
                    0xffffffff80bca015,0xffffffff80cd5210,
                    # Native address validator, CFI thunk and observed callees.
                    0xffffffff80cc30f0,0xffffffff804bd608,0xffffffff80592180,
                    0xffffffff80c60920,0xffffffff808c4520)
    for target in targets:
        item=backing(memory,tables,before,target,'execute')
        segment=next(s for s in memory.plan['segment_mapping']['segments'] if s['index']==item['segment'])
        offset=item['va']-segment['link_vaddr']
        if item['writable'] or offset+PAGE>segment['file_bytes']:
            raise ValueError('TMR continuation requires a file-backed read-only executable page')
        if not any(r['role']=='Original declared kernel footprint' and r['start']<=item['pa']
                   and item['pa']+PAGE<=r['end'] for r in memory.plan['physical_reservations']):
            raise ValueError('TMR continuation page outside original ELF ownership')
        original=memory.data[segment['source_offset']+offset:segment['source_offset']+offset+PAGE]
        if len(original)!=PAGE or original!=memory.read(item['va'],PAGE):
            raise ValueError('TMR continuation page differs from original ELF bytes')
        yield dict(**item,target=target,original_sha256=hashlib.sha256(original).hexdigest())


def snapshot_tmr_gap(session,run,phase):
    start,end=TMR_GAP
    path=run/f'tmr-gap-{phase}.bin'
    session.qmp('pmemsave',dict(val=start,size=end-start,filename=str(path)))
    if path.stat().st_size!=end-start:
        raise ValueError('Incomplete TMR gap RAM capture')
    return dict(pa=start,size=end-start,path=str(path),sha256=hashlib.sha256(path.read_bytes()).hexdigest())


def loader_allocation_pages(memory,tables,before):
    """Retain the already backed loader stack/DPCPU across the native switch."""
    plan=memory.plan
    if not plan.get('native_loader_allocation_continuity'):return
    if not plan.get('sony_tmr_hle_continue') or not plan.get('native_xstate_receipts'):
        raise ValueError('Loader allocation continuity requires the Sony XSTATE profile')
    selected=[r for r in plan['mappings'] if r['role'] in (
        'Stack bytes requested by original kernel constant',
        'DPCPU allocation derived from native template extent and 16 KiB rounding')]
    expected=[(plan['stack_va'],plan['stack_bytes']),
              (plan['stack_va']+plan['stack_bytes'],plan['dpcpu_allocation_bytes'])]
    if [(r['va'],r['size']) for r in selected]!=expected:
        raise ValueError('Loader stack/DPCPU allocation geometry differs')
    for region in selected:
        va,pa,size=region['va'],region['pa'],region['size']
        if any(x%PAGE for x in (va,pa,size)) or not 0<size<=0x10000:
            raise ValueError('Unbounded loader allocation continuity')
        if not any(r['role']=='Explicit environment, preload, native stack and DPCPU allocation'
                   and r['start']<=pa and pa+size<=r['end'] for r in plan['physical_reservations']):
            raise ValueError('Loader allocation backing is not reserved')
        for offset in range(0,size,PAGE):
            old=diagnose([(TABLES,tables)],before,40,va+offset,PAGE,access='write',supervisor_only=True)
            walk=old['parts'][0]['walk']
            if not old['allowed'] or walk['physical_address']!=pa+offset or not walk['effective_nx']:
                raise ValueError('Loader allocation translation/backing/permissions disagree')
            yield dict(va=va+offset,pa=pa+offset,target=va+offset,writable=True,executable=False,
                       role=region['role'],loader_walk=old,
                       original_sha256=hashlib.sha256(memory.read(va+offset,PAGE)).hexdigest())


def plan_extension(memory,tables,before,mode):
    """Derive one bounded coherent suffix from original instructions and modeled RAM.

    Instruction planning admits original ELF load pages only. Explicit loader
    allocations have separate opt-in provenance checks below. Dependencies end
    planning, never trigger automatic mapping. Runtime verifies every effect.
    """
    from .globe_handoff_probe import decoder,instruction
    candidate=dict(before,cr3=before['rdx'],rip=NEXT_RIP)
    model=copy.deepcopy(memory);system=copy.deepcopy(memory.cr3_system)
    pages={};path=[];stop=None;state=candidate
    def require(at,size,access):
        for va in range(at&-PAGE,(at+size+PAGE-1)&-PAGE,PAGE):
            item=backing(memory,tables,before,va,access)
            pages[va]=item
    md=decoder()
    for _ in range(4096 if mode=='continuity' else 1):
        try:
            i=instruction(md,model.loads,model.data,state['rip'])
            require(i.address,i.size,'execute')
            if mode=='instruction-page':break
            def read(at,size):
                model.check(at,size);require(at,size,'read');return model.read(at,size)
            effect=predict(i,state,read,system_state=system)
            for w in effect['writes']:
                raw=bytes.fromhex(w['bytes_hex']);require(w['address'],len(raw),'write')
                model.write(w['address'],raw)
            path.append(dict(rip=i.address,next_rip=effect['after']['rip'],bytes_hex=i.bytes.hex()))
            state=effect['after']
            if i.mnemonic=='ret' and state['rip']==0xffffffff80bca015:
                stop=dict(reason='modeled-pmap-return',rip=state['rip']);break
        except Dependency as exc:
            stop=dict(rip=state['rip'],**exc.detail);break
    else:stop=dict(reason='bounded-plan-limit',rip=state['rip'])
    layout=NativePagingExtension(physical_regions(memory),memory.pmap_regions,candidate,memory.plan['cr3_table_arena'])
    for item in pages.values():layout.map(item['va'],item['pa'],writable=item['writable'],executable=item['executable'])
    proof=dict(mode=mode,pages=list(pages.values()),predicted_path=path,planning_stop=stop,
               prediction_is_execution_evidence=False,injection_rip=before['rip'])
    if memory.plan.get('native_cr3_kernel_map_lab',{}).get('tmr_continuation_pages') is True:
        extra=[]
        for item in tmr_code_pages(memory,tables,before):
            previous=diagnose(layout.regions_after(),candidate,40,item['target'],1,access='execute',supervisor_only=True)
            layout.map(item['va'],item['pa'],writable=False,executable=True)
            mapped=diagnose(layout.regions_after(),candidate,40,item['target'],1,access='execute',supervisor_only=True)
            extra.append(dict(**item,prior_walk=previous,mapped_walk=mapped))
        if memory.plan.get('sony_tmr_hle_continue'):
            for target in (0xffffffff82e5aaa0,0xffffffff84418948,0xffffffff844177b0,
                           0xffffffff82e40ad0,0xffffffff83e08488,0xffffffff83e44080,
                           # 80CD523A feature-flag store: existing ELF BSS, RW/NX.
                           0xffffffff845ce8d8,
                           # Subsequent native reads: linker bounds, entries, descriptors.
                           0xffffffff81938180,0xffffffff8194a878,0xffffffff831c50c0,
                           0xffffffff8185b308,0xffffffff81c90b60,0xffffffff8100e660,
                           0xffffffff83d472e0):
                item=backing(memory,tables,before,target,'read')
                previous=diagnose(layout.regions_after(),candidate,40,target,1,access='read',supervisor_only=True)
                layout.map(item['va'],item['pa'],writable=item['writable'],executable=item['executable'])
                mapped=diagnose(layout.regions_after(),candidate,40,target,1,access='read',supervisor_only=True)
                extra.append(dict(**item,target=target,original_sha256=hashlib.sha256(memory.read(item['va'],PAGE)).hexdigest(),prior_walk=previous,mapped_walk=mapped))
            target=memory.plan['environment_va'];pa=memory.plan['environment_pa']
            oldwalk=diagnose([(TABLES,tables)],before,40,target,PAGE,access='read')
            if not oldwalk['allowed'] or oldwalk['parts'][0]['walk']['physical_address']!=pa:
                raise ValueError('Environment loader backing mismatch')
            item=dict(va=target,pa=pa,writable=False,executable=False,role='existing synthetic empty environment',target=target)
            previous=diagnose(layout.regions_after(),candidate,40,target,1,access='read',supervisor_only=True)
            layout.map(target,pa,writable=False,executable=False)
            mapped=diagnose(layout.regions_after(),candidate,40,target,1,access='read',supervisor_only=True)
            extra.append(dict(**item,original_sha256=hashlib.sha256(memory.read(target,PAGE)).hexdigest(),prior_walk=previous,mapped_walk=mapped))
            for item in loader_allocation_pages(memory,tables,before):
                previous=diagnose(layout.regions_after(),candidate,40,item['target'],PAGE,access='write',supervisor_only=True)
                layout.map(item['va'],item['pa'],writable=True,executable=False)
                mapped=diagnose(layout.regions_after(),candidate,40,item['target'],PAGE,access='write',supervisor_only=True)
                extra.append(dict(**item,prior_walk=previous,mapped_walk=mapped))
        proof['tmr_continuation_pages']=extra
    if memory.plan.get('sony_tmr_hle_continue'):
        # Restore declared loader footprint, not arbitrary guest allocations.
        from .pmap_batch import expected_segment
        restored=[]
        for segment in memory.plan['segment_mapping']['segments']:
            va=segment['link_vaddr'];pa=segment['staging_physical']
            size=(segment['memory_bytes']+PAGE-1)&-PAGE
            owner=next((r for r in memory.plan['physical_reservations']
                        if r['role']=='Original declared kernel footprint'
                        and r['start']<=pa and pa+size<=r['end']),None)
            if owner is None:raise ValueError('ELF continuation backing is not reserved')
            for offset in range(0,size,PAGE):
                item=backing(memory,tables,before,va+offset,'read')
                layout.map(item['va'],item['pa'],writable=item['writable'],executable=item['executable'])
            raw=expected_segment(segment,memory)
            restored.append(dict(segment=segment,owner=owner,size=size,
                                 expected_sha256=hashlib.sha256(raw).hexdigest()))
        proof['loader_continuity_segments']=restored
    if memory.plan.get('native_scratch_pte_container'):
        if not memory.plan.get('sony_tmr_hle_continue') or not memory.plan.get('experimental_large_ram'):
            raise ValueError('Temporary PTE container requires large-RAM Sony continuation')
        # Original 80AA4643/4661 reserves CADDR1 from the native VM cursor;
        # 80BCA7D3 clears its PTE even when the optional RAM test is disabled.
        # Supply the missing table container only. CADDR1 remains unmapped.
        cursor=int.from_bytes(memory.read(0xffffffff844177a0,8),'little');scratch=cursor+0x4000
        if cursor%0x4000 or not 0xffffffff80000000<=cursor<scratch<0xffffffffffff0000:
            raise ValueError('Invalid native temporary-map cursor')
        prior=diagnose(layout.regions_after(),candidate,40,scratch,1,access='read',supervisor_only=True)
        table=layout.ensure_leaf_table(scratch&-PAGE)
        root=layout.page(candidate['cr3']);slots=[n for n in range(512)
            if int.from_bytes(root[n*8:n*8+8],'little')&0x000ffffffffff000==candidate['cr3']]
        if len(slots)!=1:raise ValueError('Native recursive root slot is not unique')
        pte=(0xffff000000000000|(slots[0]<<39))+((scratch>>9)&0x7fffffffe0)
        alias=diagnose(layout.regions_after(),candidate,40,pte,8,access='write',supervisor_only=True)
        after=diagnose(layout.regions_after(),candidate,40,scratch,1,access='read',supervisor_only=True)
        if not alias['allowed'] or after['allowed'] or after['parts'][0]['walk'].get('missing_entry',{}).get('shift')!=12:
            raise ValueError('Temporary PTE container changed the scratch leaf mapping')
        proof['temporary_pte_container']=dict(cursor_global=0xffffffff844177a0,cursor=cursor,scratch_va=scratch,
            table_pa=table,pte_va=pte,prior_walk=prior,pte_walk=alias,scratch_walk=after,
            experimental=True,leaf_mapping_created=False)
    proof['edits']=layout.edits()
    return layout,proof


def inject_and_switch(remote,session,run,memory,tables,before,insn,system):
    if insn.bytes.hex()!='0f22da' or before['rip']!=CR3_RIP or before['cr3']!=TABLES:
        raise ValueError('Unexpected native CR3 injection point')
    memory.cr3_system=system
    mode=memory.plan['native_cr3_kernel_map_lab']['mode']
    layout,proof=plan_extension(memory,tables,before,mode)
    # Verify actual stopped physical RAM against the model before any mutation.
    snapshots=[]
    for pa,raw in layout.original.items():
        path=run/f'cr3-before-{pa:08x}.bin'
        session.qmp('pmemsave',dict(val=pa,size=PAGE,filename=str(path)))
        if path.read_bytes()!=raw:raise ValueError('Native table preimage differs from physical RAM')
        owner=next(r for r in memory.pmap_regions if r['pa']<=pa and pa+PAGE<=r['pa']+r['size'])
        snapshots.append(dict(pa=pa,path=str(path),sha256=hashlib.sha256(raw).hexdigest(),owner=owner))
    code=backing(memory,tables,before,NEXT_RIP,'execute')
    path=run/'cr3-original-code-page.bin'
    session.qmp('pmemsave',dict(val=code['pa'],size=PAGE,filename=str(path)))
    if path.read_bytes()!=memory.read(code['va'],PAGE):raise ValueError('Original code physical backing differs')
    proof.update(table_preimages=snapshots,code_backing=dict(**code,path=str(path),sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
    if 'tmr_continuation_pages' in proof:
        proof['tmr_code_readbacks']=[]
        for item in proof['tmr_continuation_pages']:
            path=run/f'tmr-code-{item["pa"]:08x}.bin'
            session.qmp('pmemsave',dict(val=item['pa'],size=PAGE,filename=str(path)))
            observed=path.read_bytes()
            if len(observed)!=PAGE or hashlib.sha256(observed).hexdigest()!=item['original_sha256']:
                raise ValueError('TMR continuation code readback differs from the original ELF')
            proof['tmr_code_readbacks'].append(dict(pa=item['pa'],path=str(path)))
    if 'loader_continuity_segments' in proof:
        from .pmap_batch import expected_segment
        proof['loader_continuity_readbacks']=[]
        for item in proof['loader_continuity_segments']:
            segment=item['segment'];path=run/f'loader-continuity-{segment["index"]}.bin'
            session.qmp('pmemsave',dict(val=segment['staging_physical'],size=segment['memory_bytes'],filename=str(path)))
            raw=path.read_bytes()
            if raw!=expected_segment(segment,memory) or hashlib.sha256(raw).hexdigest()!=item['expected_sha256']:
                raise ValueError('ELF continuation physical preimage differs')
            proof['loader_continuity_readbacks'].append(dict(path=str(path),sha256=item['expected_sha256']))
    # qtest physical RAM writes are confined to explicit zero slots/owned arena.
    # Populate children before linking them into the existing native hierarchy.
    for edit in sorted(proof['edits'],key=lambda e:not memory.plan['cr3_table_arena']['pa']<=e['pa']<memory.plan['cr3_table_arena']['pa']+memory.plan['cr3_table_arena']['size']):
        raw=bytes.fromhex(edit['after_hex'])
        session.qtest(f'writeq {edit["pa"]:#x} {int.from_bytes(raw,"little"):#x}')
        for r,b in zip(memory.pmap_regions,memory.buffers):
            if r['pa']<=edit['pa']<r['pa']+r['size']:
                off=edit['pa']-r['pa'];b[off:off+8]=raw;break
    for pa,raw in layout.pages.items():
        path=run/f'cr3-after-{pa:08x}.bin'
        session.qmp('pmemsave',dict(val=pa,size=PAGE,filename=str(path)))
        if path.read_bytes()!=bytes(raw):raise ValueError('Injected physical table readback differs')
    if remote.architectural_registers()!=before:raise ValueError('Injection changed CPU state')
    packet=remote.command('s');after=remote.architectural_registers()
    expected=dict(before,cr3=before['rdx'],rip=NEXT_RIP)
    if not packet.startswith(('T05','S05')) or after!=expected:raise ValueError('Native MOV CR3 effect differs')
    proof['fetch_after']=diagnose(physical_regions(memory),after,40,NEXT_RIP,6,access='execute')
    if not proof['fetch_after']['allowed']:raise ValueError('CR3 extension did not restore instruction translation')
    item=dict(rip=before['rip'],bytes_hex=insn.bytes.hex(),mnemonic=insn.mnemonic,operands=insn.op_str,
              before=before,after=after,reads=[],writes_before=[],writes_after=[],retired=True,
              mode='native-cr3-kernel-map-lab',flags_mask=-1,rep_iterations=None,stop_packet=packet,extension=proof)
    memory.active_cr3=True;memory.cr3_access_entries={}
    return item,after


def check_access(memory,state,at,size,access):
    result=diagnose(physical_regions(memory),state,40,at,size,access=access,supervisor_only=True)
    if not result['allowed']:
        raise Dependency('native-cr3-'+access+'-translation',address=at,size=size,walk=result)
    if memory.plan.get('experimental_large_ram'):
        found=memory.region(at,size)
        if found:
            region,_=found
            for part in result['parts']:
                w=part['walk'];expected=region['pa']+w['virtual_address']-region['va']
                if w['physical_address']!=expected:raise ValueError('Native alias disagrees with owned physical backing')
    return result


def record_access(memory,result,access):
    for part in result['parts']:
        steps=part['walk']['steps']
        for n,s in enumerate(steps):
            pa=s['entry_physical'];mask=0x20|(0x40 if access=='write' and n==len(steps)-1 else 0)
            memory.cr3_access_entries[pa]=memory.cr3_access_entries.get(pa,0)|mask


def reconcile_ad(memory,region,actual):
    """Admit only hardware A/D additions on entries used by retired accesses."""
    buffer=memory.buffers[memory.pmap_regions.index(region)];changes=[]
    if len(actual)!=len(buffer):raise ValueError('Incomplete physical pmap observation')
    if actual==buffer:return changes
    for page in range(0,len(buffer),4096):
        if buffer[page:page+4096]==actual[page:page+4096]:continue
        for offset in range(page,min(page+4096,len(buffer)),8):
            old=int.from_bytes(buffer[offset:offset+8],'little');new=int.from_bytes(actual[offset:offset+8],'little')
            if old==new:continue
            pa=region['pa']+offset;mask=memory.cr3_access_entries.get(pa,0)
            if old&~new or (old^new)&~mask:raise ValueError(f'Unexplained physical pmap change at {pa:#x}')
            changes.append(dict(pa=pa,before=old,after=new,permitted_hardware_mask=mask))
    buffer[:]=actual
    return changes
