"""Audit RAM coverage and translations for the captured ID 1 pmap request."""
import hashlib
from pathlib import Path

from .early_paging import PhysicalCapture, inventory
from .native_cr3_lab import TMR_GAP
from .paging_harness import PAGE, diagnose


def digest(data):
    return hashlib.sha256(data).hexdigest()


def audit_tmr_memory(report, ram, physical):
    start,end=TMR_GAP
    plan=report['handoff']['plan']
    state=report['final_registers']
    if (state['rip'],state['rax'],state['rbx'],state['rcx']+state['rdx'])!=(
            0xffffffff80dc24df,0x14,1,end):
        raise ValueError('TMR memory audit requires the captured ID 1 frontier')
    if not report['live_e820_matches_profile'] or report['vmmcall_observation']['instruction_attempted']:
        raise ValueError('TMR memory audit requires verified live RAM geometry and the original stop')
    copies={}
    for phase in ('entry','stop'):
        capture=report['tmr_gap_snapshots'][phase]
        raw=Path(capture['path']).read_bytes()
        if (capture['pa'],capture['size'],len(raw),capture['sha256'])!=(start,end-start,end-start,digest(raw)):
            raise ValueError('TMR gap capture is invalid')
        copies[phase]=raw

    metadata=next(r for r in plan['pmap_regions'] if r['pa']+r['size']==start)
    batch=next(s for s in report['steps'] if s['mode']=='native-pmap-batch' and s['rip']==0xffffffff80aa37b6)
    before=batch['before']
    used=before['rsi']
    used_end=metadata['pa']+used
    if (before['rbx'],before['r15'],before['rdi'],before['r14'])!=(
            metadata['pa'],metadata['va'],metadata['va']+used,0xffff):
        raise ValueError('Metadata batch endpoint disagrees with the pmap allocation')
    pool=next(r for r in plan['pmap_regions'] if r['pa']==state['rcx'])
    if (used != pool['size']//PAGE*48 or ((used_end+PAGE-1)&-PAGE)!=start
            or ((used_end+0xffff)&-0x10000)!=end):
        raise ValueError('TMR request end is unsupported by the captured alignment inputs')

    reservations=list(plan['physical_reservations'])
    reservations.extend(dict(start=r['pa'],end=r['pa']+r['size'],role=r['role']) for r in plan['pmap_regions'])
    # Structural enumeration only. Every reported alias is walked below with the
    # unmodified captured CR4 to check its effective supervisor permissions.
    structure=dict(state,cr4=state['cr4']&~((1<<20)|(1<<21)))
    census=inventory(PhysicalCapture(physical).read,structure,40)

    def aliases(pa):
        results=[]
        for leaf in census['leaves']:
            if not leaf['pa']<=pa<leaf['pa']+leaf['size']:
                continue
            va=leaf['va']+pa-leaf['pa']
            access='execute' if leaf['executable'] else 'read'
            verified=diagnose(physical,state,40,va,PAGE,access=access,supervisor_only=True)
            walk=verified['parts'][0]['walk']
            if not verified['allowed'] or walk['physical_address']!=pa:
                raise ValueError('Alias disagrees with the independent access walk')
            results.append(dict(va=hex(va),size=leaf['size'],writable=walk['effective_writable'],
                                executable=not walk['effective_nx'],user=walk['effective_user']))
        return results

    pages=[]
    for pa in range(start,end,PAGE):
        e820=next(x for x in ram['e820'] if x['base']<=pa and pa+PAGE<=x['end'])
        efi=next(x for x in plan['efi_descriptors'] if x['physical']<=pa and pa+PAGE<=x['end'])
        overlaps=[r['role'] for r in reservations if r['start']<pa+PAGE and pa<r['end']]
        if e820['type']!=1 or efi['type']!=7 or overlaps or pa in census['table_pages']:
            raise ValueError('TMR alignment tail conflicts with known RAM ownership or contains an active table')
        offset=pa-start
        entry=copies['entry'][offset:offset+PAGE]
        stop=copies['stop'][offset:offset+PAGE]
        pages.append(dict(pa=hex(pa),backing='QEMU BIOS E820 usable RAM, physical readback at entry and stop',
                          e820_type=e820['type'],efi_type=efi['type'],known_reservations=overlaps,
                          loader_allocation=False,active_table_page=False,
                          basis='64 KiB TMR endpoint alignment beyond the 4 KiB pmap allocation',
                          ownership='unassigned in lab; Sony platform ownership unknown',
                          entry_sha256=digest(entry),stop_sha256=digest(stop),same_at_checkpoints=entry==stop,
                          entry_zero=not any(entry),stop_zero=not any(stop),native_aliases=aliases(pa)))

    code=[]
    for item in report['native_cr3_kernel_map_lab']['tmr_continuation_pages']:
        linked=diagnose(physical,state,40,item['va'],PAGE,access='execute',supervisor_only=True)
        w=linked['parts'][0]['walk']
        if not linked['allowed'] or (w['physical_address'],w['page_size'],w['effective_writable'],
                w['effective_nx'],w['effective_user'])!=(item['pa'],PAGE,False,False,False):
            raise ValueError('TMR continuation page failed final supervisor RX walk')
        code.append(dict(target=hex(item['target']),pa=hex(item['pa']),segment=item['segment'],
                         code_sha256=item['original_sha256'],prior_walk=item['prior_walk'],
                         final_walk=linked,all_final_aliases=aliases(item['pa'])))

    return dict(pages=pages, gap_start=hex(start),gap_end=hex(end), metadata_base=hex(metadata['pa']),
                metadata_byte_length=used,metadata_end=hex(used_end),request_aligned_end=hex(end),
                allocation_end=hex(start),allocation_granted=False,
                contents_scope='Entry and stop physical snapshots; intermediate writes are not excluded',
                reference_scope='Active paging structures and aliases; arbitrary data pointers outside this census are not excluded',
                loader_policy='No loader reservation or allocation covers the tail; an explicit decision to leave it unused was not recovered',
                table_pages_checked=len(census['table_pages']),mapping_leaves_checked=len(census['leaves']),
                source_batch_range=[hex(batch['rip']),hex(batch['after']['rip'])],
                source_batch_instructions_counted=False,code_pages=code,
                snapshot_sha256={phase:digest(raw) for phase,raw in copies.items()})
