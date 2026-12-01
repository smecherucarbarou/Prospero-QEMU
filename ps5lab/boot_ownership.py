"""Byte-range ownership checks for the existing laboratory handoff.

Reservations, mapped hardware pages and ELF-owned bytes are different things.
In particular, page rounding never grants ownership of an external RELA target.
"""
from .globe_handoff import physical_to_kernel, kernel_to_physical


def disjoint_ranges(rows, limit=1 << 64):
    ordered=sorted(rows,key=lambda r:r['start'])
    for r in ordered:
        if not isinstance(r['start'],int) or not isinstance(r['end'],int) or not 0<=r['start']<r['end']<=limit:
            raise ValueError('Invalid owned interval: '+str(r.get('role','unnamed')))
    for a,b in zip(ordered,ordered[1:]):
        if a['end']>b['start']:
            raise ValueError('Overlapping owners: '+str(a.get('role','unnamed'))+' / '+str(b.get('role','unnamed')))
    return ordered


def validate_preload_layout(contract,plan):
    loads=[s for s in contract['program_headers'] if s['type']==1]
    virtual=[dict(start=s['vaddr'],end=s['vaddr']+s['memsz'],role=f"ELF PT_LOAD {s['index']}") for s in loads]
    virtual += [dict(start=r['va'],end=r['va']+r['size'],role=r['role']) for r in plan['mappings']]
    disjoint_ranges(virtual)
    disjoint_ranges(plan['physical_reservations'])
    words=plan['words']
    reservations=plan['physical_reservations']
    for r in plan['mappings']:
        if any(r[k]%4096 for k in ('va','pa','size')) or r['size']<=0:
            raise ValueError('Unaligned loader allocation')
        if not 0<=r['pa']<r['pa']+r['size']<=plan['ram_bytes']:
            raise ValueError('Loader allocation exceeds actual RAM')
        if r['pa']<plan['environment_pa']:
            raise ValueError('New loader allocation aliases an earlier memory owner')
        for offset in (0,r['size']-1):
            va=r['va']+offset;pa=r['pa']+offset
            if physical_to_kernel(pa,words['window_word'],words['physical_delta'])!=va or kernel_to_physical(va,words['window_word'],words['physical_delta'])!=pa:
                raise ValueError('Loader allocation has inconsistent pointer conversion')
        if not any(p['efi_type']==2 and p['start']<=r['pa'] and r['pa']+r['size']<=p['end'] for p in reservations):
            raise ValueError('Loader allocation has no owning physical reservation')
        if any(r['va']<q['target']+8 and q['target']<r['va']+r['size'] for q in contract['relocations']):
            raise ValueError('Loader allocation aliases an ELF relocation destination')
    if plan['module_pfn']<<12!=plan['module_page'] or plan['end_pfn']<<12!=plan['reservation_end']:
        raise ValueError('PFN handoff disagrees with allocation ownership')
    for virtual,physical in (('module_va','module_page'),('environment_va','environment_pa'),('stack_va','reservation_end')):
        if virtual in plan and physical_to_kernel(plan[physical],words['window_word'],words['physical_delta'])!=plan[virtual]:
            raise ValueError('Handoff pointer disagrees with owned physical address')
        if virtual in plan and not any(r['va']<=plan[virtual]<r['va']+r['size'] for r in plan['mappings']):
            raise ValueError('Handoff pointer does not select an explicit allocation')
    if plan['quarantine_va_end']>plan['environment_va'] or plan['quarantine_pa_end']>plan['environment_pa']:
        raise ValueError('Disputed region overlaps new loader allocation')
    return True


def ownership_map(contract,plan):
    validate_preload_layout(contract,plan)
    rows=[]
    for s in contract['program_headers']:
        if s['type']!=1:continue
        start=s['vaddr'];initialized=start+s['filesz'];end=start+s['memsz']
        for a,b,kind in ((start,initialized,'confirmed ELF file bytes'),(initialized,end,'confirmed declared zero-fill')):
            if a<b:rows.append(dict(start=a,end=b,role=f"PT_LOAD {s['index']}: {kind}",
                ownership='declared',basis='original ELF program header',mapped_in_baseline=True))
    end=max(r['end'] for r in rows)
    rounded=(end+4095)&~4095
    if end<rounded:
        rows.append(dict(start=end,end=rounded,role='hardware page slack; no ELF byte ownership',
            ownership='unknown',basis='4 KiB page granularity only',mapped_in_baseline=True,
            relocation_writes_permitted=False))
    if rounded<plan['quarantine_va_end']:
        rows.append(dict(start=rounded,end=plan['quarantine_va_end'],role='disputed relocation/pointer-address quarantine',
            ownership='unknown',basis='RELA lower bounds; object sizes/content not recovered',mapped_in_baseline=False,
            relocation_writes_permitted=False))
    rows += [dict(start=r['va'],end=r['va']+r['size'],physical_start=r['pa'],role=r['role'],
        ownership='laboratory allocation',basis='explicit current handoff plan; not captured Sony state',
        mapped_in_baseline=True) for r in plan['mappings']]
    disjoint_ranges(rows)
    return dict(schema='globe700-byte-ownership-v1',virtual_ranges=rows,
        physical_reservations=plan['physical_reservations'],
        page_slack_does_not_resolve_external_relocations=True,
        authentic_sony_allocation_contract=False)
