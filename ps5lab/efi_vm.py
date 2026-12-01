"""Independent byte ownership and conservative Sony VM prerequisites.

No builder/parser imports: wire fields, FlatView and E820 are checked against
each other. The free-page view is a laboratory safety policy, not a claim that
Sony's platform-specific map-adjustment or pmap bootstrap has executed.
"""
import re
import struct

LIMIT = 1 << 64
EFI_PAGE = 0x1000
VM_PAGE = 0x4000
NATIVE_RAM_TYPES = frozenset((1, 2, 3, 4, 7))  # BT mask 0x9e at 80bcdfa4


def extent(start, end):
    if not isinstance(start, int) or not isinstance(end, int) or not 0 <= start < end < LIMIT:
        raise ValueError('Invalid or wrapping half-open extent')
    return start, end


def disjoint(rows, start='start', end='end'):
    ordered = sorted(rows, key=lambda r: r[start])
    for r in ordered:
        extent(r[start], r[end])
    if any(a[end] > b[start] for a, b in zip(ordered, ordered[1:])):
        raise ValueError('Overlapping physical owners/descriptors')
    return ordered


def e820_wire(raw):
    rows = []
    cursor = 0
    while cursor < len(raw):
        if len(raw)-cursor < 4:
            raise ValueError('Truncated E820 length')
        size, = struct.unpack_from('<I', raw, cursor)
        if not 20 <= size <= 256 or cursor+4+size > len(raw):
            raise ValueError('Truncated E820 record')
        base, length, kind = struct.unpack_from('<QQI', raw, cursor+4)
        extent(base, base+length)
        if kind not in (1, 2, 3, 4, 5):
            raise ValueError('Unknown E820 type')
        rows.append(dict(start=base, end=base+length, type=kind, record_offset=cursor))
        cursor += 4+size
    if not rows:
        raise ValueError('Empty E820')
    return disjoint(rows)


def efi_wire(raw):
    if len(raw) < 32:
        raise ValueError('Truncated EFI header')
    size, stride, version = struct.unpack_from('<QQI', raw)
    if not 40 <= stride <= 256 or stride % 8 or size % stride or version != 1 or size+32 != len(raw):
        raise ValueError('Invalid EFI geometry')
    if not 0 < size//stride < (1 << 31):
        raise ValueError('Native signed descriptor count invalid')
    rows = []
    for offset in range(32, len(raw), stride):
        kind, pad, base, virtual, pages, attr = struct.unpack_from('<II4Q', raw, offset)
        extent(base, base+pages*EFI_PAGE)
        if pad or base % EFI_PAGE or virtual or kind > 14:
            raise ValueError('Invalid EFI descriptor fields')
        rows.append(dict(start=base, end=base+pages*EFI_PAGE, type=kind,
                         pages=pages, attributes=attr, descriptor_offset=offset))
    # Preserve original order for the native insertion model, validate sorted copy.
    disjoint(rows)
    if sum(r['type'] in (9, 10) for r in rows) >= 10:
        raise ValueError('Native auxiliary ACPI map capacity exceeded')
    return rows


def flatview(text):
    views=re.split(r'^FlatView #[0-9]+\s*$',text,flags=re.M)
    selected=[v for v in views if 'AS "memory", root: system' in v]
    if len(selected)==1:memory=selected[0]
    elif not re.search(r'^\s*AS ',text,re.M):
        memory=text.split('FlatView #1',1)[0]  # Legacy headerless captures.
    else:raise ValueError('System memory FlatView is not unique')
    rows = []
    pattern = r'^\s+([0-9a-f]+)-([0-9a-f]+) \(prio [^,]+, (ram|rom|i/o)\): ([^\r\n]+)'
    for m in re.finditer(pattern, memory, re.M):
        rows.append(dict(start=int(m[1], 16), end=int(m[2], 16)+1,
                         kind=m[3], name=m[4].strip()))
    if not rows:
        raise ValueError('No system FlatView')
    return disjoint(rows)


def union(ranges):
    out = []
    for start, end in sorted(ranges):
        extent(start, end)
        if out and start <= out[-1][1]:
            out[-1] = (out[-1][0], max(end, out[-1][1]))
        else:
            out.append((start, end))
    return out


def covered(start, end, ranges):
    return any(a <= start and end <= b for a, b in union(ranges))


def vm_inward(start, end):
    extent(start, end)
    rounded = (start+VM_PAGE-1)//VM_PAGE*VM_PAGE
    if rounded >= LIMIT:
        raise ValueError('VM roundup overflow')
    end = end//VM_PAGE*VM_PAGE
    return (rounded, end) if rounded < end else None


def native_insert_model(ranges):
    """Literal bounded 80bc88e0 behavior with its next-empty-pair sentinel.

    Overlaps are ignored with success; prepend takes precedence over extending
    the left neighbor. This intentionally does not implement an ideal union.
    Validated input must have nonwrapping endpoints before calling this model.
    """
    words = [0]*32
    count = 0
    events = []
    for base, end in ranges:
        extent(base, end)
        at = 0
        while at <= count and words[at+1] <= base:
            at += 2
        if at > count:
            at = count
        elif end > words[at]:
            events.append('overlap-ignored-success')
            continue
        if end == words[at]:
            words[at] = base
            events.append('prepend')
        elif at > 0 and words[at-1] == base:
            words[at-1] = end
            events.append('extend-left')
        else:
            old = count
            count += 2
            if count == 30:
                raise ValueError('Native interval capacity (14 ranges) exceeded')
            words[at+2:old+2] = words[at:old]
            words[at:at+2] = [base, end]
            events.append('insert')
    return dict(ranges=[words[n:n+2] for n in range(0, count, 2)],
                next_empty_index=count, caller_last_start_index=count-2, events=events)


def validate_native_efi(raw):
    """Fail closed before the native converter's unchecked arithmetic/capacity."""
    rows = efi_wire(raw)
    native_insert_model([(d['start'], d['end']) for d in rows if d['type'] in NATIVE_RAM_TYPES])
    return True


def preload_wire(raw):
    cursor = 0
    records = {}
    while cursor+8 <= len(raw) and cursor < 4096:
        tag, size = struct.unpack_from('<II', raw, cursor)
        if not tag:
            if size or cursor+8 != len(raw):
                raise ValueError('Invalid preload terminator')
            return records
        if tag in records or cursor+8+size > len(raw):
            raise ValueError('Duplicate/truncated preload record')
        records[tag] = raw[cursor+8:cursor+8+size]
        cursor += (size+15)//8*8
    raise ValueError('Unterminated/oversize preload')


def allocation_owners(contract, plan, payload):
    """Recompute PT_LOAD physical ownership, splitting file/BSS/page slack.

    Affine placement is a checked lab input, never inferred Sony hardware state.
    Raw allocations remain 4K aligned; page size does not require each object
    (such as a stack) to own an entire aligned VM page at this bootstrap stage.
    """
    words = plan['words']
    selector = (0x1fe+(words['window_word'] >> 30)) & 0xffffffff
    base = ((selector | 0xfffffffffffffe00) << 30) & (LIMIT-1)
    delta = words['physical_delta']
    def physical(va):
        pa = va-base+delta
        if not 0 <= pa < LIMIT:
            raise ValueError('Affine physical conversion overflow')
        return pa
    owners = []
    reservations = plan['physical_reservations']
    disjoint(reservations)
    loads = [s for s in contract['program_headers'] if s['type'] == 1]
    physical_loads = []
    for s in loads:
        start = physical(s['vaddr'])
        initialized = start+s['filesz']
        end = start+s['memsz']
        physical_loads.append(dict(start=start, end=end))
        for a, b, role in ((start, initialized, 'original file bytes'), (initialized, end, 'declared zero-fill')):
            if a < b:
                owners.append(dict(start=a, end=b, efi_type=2, role=f"PT_LOAD {s['index']} {role}"))
        allocation = next(r for r in plan['segment_mapping']['segments'] if r['index'] == s['index'])
        if (allocation['staging_physical'], allocation['memory_bytes'], allocation['link_vaddr']) != (start, s['memsz'], s['vaddr']):
            raise ValueError('PT_LOAD staging/affine placement mismatch')
    disjoint(physical_loads)
    image_start = min(r['start'] for r in physical_loads)
    image_end = max(r['end'] for r in physical_loads)
    page_end = (image_end+EFI_PAGE-1)//EFI_PAGE*EFI_PAGE
    if image_end < page_end:
        owners.append(dict(start=image_end, end=page_end, efi_type=2, unknown=True,
                           role='Hardware page slack: mapped but not ELF owned'))
    if page_end != plan['quarantine_pa_start'] or physical(plan['quarantine_va_end']) != plan['environment_pa']:
        raise ValueError('Quarantine physical/virtual boundary mismatch')
    if plan['quarantine_pa_end'] != plan['environment_pa']:
        raise ValueError('Quarantine end mismatch')
    # Preserve any holes between segments as unknown, never grant ELF ownership.
    for a,b in zip(sorted(physical_loads,key=lambda r:r['start']), sorted(physical_loads,key=lambda r:r['start'])[1:]):
        if a['end'] < b['start']:
            owners.append(dict(start=a['end'], end=b['start'], efi_type=2, unknown=True, role='PT_LOAD gap'))
    mappings = plan['mappings']
    for m in mappings:
        if m['pa'] != physical(m['va']) or m['pa'] % EFI_PAGE or m['size'] % EFI_PAGE:
            raise ValueError('Allocation address/alignment mismatch')
        owners.append(dict(start=m['pa'], end=m['pa']+m['size'], efi_type=2, role=m['role']))
    image_reservations = [r for r in reservations if r['start'] == image_start and r['end'] == page_end and r['efi_type'] == 2]
    if len(image_reservations) != 1:
        raise ValueError('Missing exact kernel image reservation')
    alloc_start = min(m['pa'] for m in mappings)
    alloc_end = max(m['pa']+m['size'] for m in mappings)
    for r in reservations:
        if r['efi_type'] == 11 or r in image_reservations:
            continue
        if r['start'] == alloc_start and r['end'] == alloc_end and r['efi_type'] == 2:
            continue
        owners.append(dict(start=r['start'], end=r['end'], efi_type=r['efi_type'], role=r['role'],
            unknown=r['start'] == page_end, ram_required=r['start'] != 0))
    disjoint(owners)
    for r in owners:
        if not covered(r['start'], r['end'], [(q['start'],q['end']) for q in reservations if q['efi_type'] == r['efi_type']]):
            raise ValueError('Allocation has no matching physical reservation')
    # All unresolved target bytes, including the tail of the last mapped HW
    # page, stay outside declared ELF ownership and new lab allocations.
    unknown_targets = [r for r in contract['relocations'] if not r['target_in_declared_load_memory']]
    unknown_coverage = [(r['start'],r['end']) for r in owners if r.get('unknown')]
    for r in unknown_targets:
        pa = physical(r['target'])
        if not covered(pa, pa+8, unknown_coverage):
            raise ValueError('External RELA destination escapes unknown quarantine')
    rec = preload_wire(payload)
    expected = {3: image_start, 4: image_end-image_start, 0x8008: plan['reservation_end'], 0x8006: plan['environment_pa']}
    for tag, value in expected.items():
        if rec.get(tag) != struct.pack('<Q',value):
            raise ValueError('Preload pointer/length disagrees with ownership')
    if plan['module_page'] != plan['module_pfn']*EFI_PAGE or plan['reservation_end'] != plan['end_pfn']*EFI_PAGE:
        raise ValueError('Hardware PFN field mismatch')
    return owners, rec[0x9004]


def carve_high(ranges, size, alignment=VM_PAGE):
    """Independently checked high-end carve prerequisite, no guest writes.

    Corresponds to end-size then AND -alignment at 80bc8a80..8a8c.
    A split preserves both fragments, including unused alignment padding.
    """
    if not 0 < size < LIMIT or alignment < 1 or alignment & (alignment-1):
        raise ValueError('Invalid allocation size/alignment')
    out = [list(r) for r in ranges]
    disjoint([dict(start=a, end=b) for a, b in out])
    for n in range(len(out)-1, -1, -1):
        a, b = out[n]
        if b-a < size:
            continue
        start = (b-size) & -alignment
        if start < a or start == 0:
            continue
        end = start+size
        remaining = ([ [a, start] ] if a < start else []) + ([ [end, b] ] if end < b else [])
        out[n:n+1] = remaining
        if len(out) > 14:
            raise ValueError('Carve exceeds conservative native map capacity')
        return dict(start=start, end=end, size=size, alignment=alignment, remaining=out)
    raise ValueError('No physical interval fits allocation')


def vm_metadata_dry_run(ranges, dump_ranges=None):
    """Two confirmed startup costs on an explicitly hypothetical phys_avail.

    80d34486..4497: bitmap = roundup(ceil(max_end_PFN/8),16K).
    80d34580..45be: page records = roundup(sum(pages)*0x78,16K).
    Sony selects the largest interval and also allocates other objects before
    these. This partial dry-run does not predict the final native free map.
    """
    dump_ranges = ranges if dump_ranges is None else dump_ranges
    disjoint([dict(start=a,end=b) for a,b in ranges])
    disjoint([dict(start=a,end=b) for a,b in dump_ranges])
    if not ranges or not dump_ranges or any(a % VM_PAGE or b % VM_PAGE for a,b in [*ranges,*dump_ranges]):
        raise ValueError('Metadata requires whole VM pages')
    pages = sum((b-a)//VM_PAGE for a,b in ranges)
    max_pfn = max(b for _,b in dump_ranges)//VM_PAGE
    bitmap = ((max_pfn+7)//8+VM_PAGE-1)//VM_PAGE*VM_PAGE
    records = pages*0x78
    rounded = (records+VM_PAGE-1)//VM_PAGE*VM_PAGE
    # The native bitmap roundup uses 32-bit EAX; reject rather than simulate
    # wrapping it. IMUL of the page-record count must also stay representable.
    if (max_pfn+7)//8+VM_PAGE-1 >= 1 << 31 or records >= LIMIT:
        raise ValueError('Native metadata arithmetic overflow')
    selected = max(ranges, key=lambda r:r[1]-r[0])
    top = selected[1]
    bitmap_start = top-bitmap
    records_start = (bitmap_start-records)//VM_PAGE*VM_PAGE
    if bitmap_start < selected[0] or records_start < selected[0]:
        raise ValueError('Largest interval cannot fit known VM metadata')
    return dict(input_phys_avail=[list(r) for r in ranges],input_dump_avail=[list(r) for r in dump_ranges],
        input_pages=pages, max_end_pfn=max_pfn,
        bitmap_bytes=bitmap, record_stride=0x78, record_bytes=records,
        rounded_record_bytes=rounded, selected_largest_interval=list(selected),
        bitmap_range=[bitmap_start,top], page_record_range=[records_start,bitmap_start],
        known_bytes_reserved=top-records_start,
        remaining_selected_range=[selected[0],records_start],
        additional_native_metadata_costs_unknown=True, committed_allocation=False)


def verify_topology(e820, efi, flat, ram_bytes, owners):
    """Sweep all physical boundaries; every byte gets explicit provenance."""
    if ram_bytes % EFI_PAGE or not 0 < ram_bytes <= 2 << 30:
        raise ValueError('Invalid guest RAM boundary')
    disjoint(e820); disjoint(efi); disjoint(flat); disjoint(owners)
    backing = [(r['start'], r['end']) for r in flat if r['kind'] == 'ram' and r['name'].startswith('pc.ram')]
    usable = [(r['start'], r['end']) for r in e820 if r['type'] == 1]
    for r in e820:
        if r['type'] == 1 and (r['end'] > ram_bytes or not covered(r['start'], r['end'], backing)):
            raise ValueError('E820 RAM lacks writable FlatView backing')
    for o in owners:
        if o['end'] > ram_bytes:
            raise ValueError('Owner exceeds guest RAM')
        if o.get('ram_required', True) and not covered(o['start'], o['end'], usable):
            raise ValueError('Owner is outside usable E820 RAM')
        if o.get('ram_required', True) and not covered(o['start'], o['end'], backing):
            raise ValueError('Owner lacks writable backing')
    for d in efi:
        a, b = extent(d['start'], d['end'])
        if a % EFI_PAGE or b % EFI_PAGE:
            raise ValueError('EFI descriptor alignment')
        if d['type'] in NATIVE_RAM_TYPES:
            if b > ram_bytes or not covered(a, b, usable) or not covered(a, b, backing):
                raise ValueError('EFI advertises nonexistent/nonusable RAM')
            if d['attributes'] != 8:
                raise ValueError('Unexpected laboratory RAM attributes')
        if d['type'] == 7 and any(a < o['end'] and o['start'] < b for o in owners):
            raise ValueError('Conventional EFI overlaps reserved owner')
        if d['type'] == 2 and not covered(a, b, [(o['start'], o['end']) for o in owners if o.get('efi_type') == 2]):
            raise ValueError('Loader EFI has no allocation owner')
        if d['type'] == 11:
            mmio = [(r['start']//EFI_PAGE*EFI_PAGE,
                     (r['end']+EFI_PAGE-1)//EFI_PAGE*EFI_PAGE) for r in flat if r['kind'] == 'i/o']
            if d['attributes'] != 1 or not covered(a, b, mmio):
                raise ValueError('Unobserved MMIO descriptor')
        if d['type'] not in NATIVE_RAM_TYPES | {11}:
            if d['attributes'] != (8 if b <= ram_bytes else 1):
                raise ValueError('Unexpected laboratory reserved attributes')
            reserved = [(r['start']//EFI_PAGE*EFI_PAGE, (r['end']+EFI_PAGE-1)//EFI_PAGE*EFI_PAGE)
                        for r in e820 if r['type'] != 1]
            reserved += [(o['start']//EFI_PAGE*EFI_PAGE, (o['end']+EFI_PAGE-1)//EFI_PAGE*EFI_PAGE)
                         for o in owners if o.get('efi_type', 0) == d['type']]
            if not covered(a, b, reserved):
                raise ValueError('Reserved EFI lacks E820/allocation provenance')
    # Every usable E820 byte must have a descriptor or be excluded deliberately.
    for a, b in usable:
        if not covered(a, b, [(d['start'], d['end']) for d in efi]+[(o['start'], o['end']) for o in owners]):
            raise ValueError('Unexplained EFI hole in E820 RAM')
    for o in owners:
        expected = o.get('efi_type', 0)
        if not covered(o['start'], o['end'], [(d['start'], d['end']) for d in efi if d['type'] == expected]):
            raise ValueError('Owner EFI type mismatch or missing reservation')
    endpoints = sorted({0, ram_bytes} | {x for rows in (e820, efi, flat, owners) for r in rows for x in (r['start'], r['end'])})
    normalized = []
    for a, b in zip(endpoints, endpoints[1:]):
        e = next((r for r in e820 if r['start'] <= a < r['end']), None)
        d = next((r for r in efi if r['start'] <= a < r['end']), None)
        f = next((r for r in flat if r['start'] <= a < r['end']), None)
        o = next((r for r in owners if r['start'] <= a < r['end']), None)
        state = ('unknown-quarantine' if o and o.get('unknown') else
                 'reserved' if o and not o.get('ram_required',True) else 'boot-owned' if o else
                 'free-candidate' if d and d['type'] == 7 else 'reserved' if d or e or f else 'unmapped-hole')
        normalized.append(dict(start=a, end=b, state=state, owner=o['role'] if o else None,
            e820_record=e['record_offset'] if e else None, e820_type=e['type'] if e else None,
            efi_descriptor=d['descriptor_offset'] if d else None, efi_type=d['type'] if d else None,
            flatview=f['name'] if f else None, flatview_kind=f['kind'] if f else None,
            confirmed_writable_usable_ram=bool(e and e['type']==1 and f and f['kind']=='ram' and f['name'].startswith('pc.ram')),
            provenance=[key for key, r in (('captured-e820', e), ('preload-wire', d), ('captured-flatview', f), ('allocation-or-PT_LOAD', o)) if r]))
    free = union((r['start'], r['end']) for r in normalized if r['state'] == 'free-candidate')
    safe = [v for a, b in free if (v := vm_inward(a, b))]
    safe_bytes = sum(b-a for a, b in safe)
    # Page-level classification below RAM, compressed only when state AND source
    # byte intervals match. Mixed pages are never promoted to free.
    pages = []
    for a in range(0, ram_bytes, VM_PAGE):
        b = min(a+VM_PAGE, ram_bytes)
        indices = [n for n, r in enumerate(normalized) if a < r['end'] and r['start'] < b]
        state = 'allocatable-candidate' if b-a == VM_PAGE and covered(a, b, safe) else (
            'mixed-reserved-page' if len({normalized[n]['state'] for n in indices}) > 1 else normalized[indices[0]]['state'])
        if pages and pages[-1]['end'] == a and (pages[-1]['state'], pages[-1]['physical_intervals']) == (state, indices):
            pages[-1]['end'] = b
            pages[-1]['pages'] += 1
        else:
            pages.append(dict(start=a, end=b, first_pfn=a//VM_PAGE, pages=1, state=state, physical_intervals=indices))
    native = native_insert_model([(d['start'], d['end']) for d in efi if d['type'] in NATIVE_RAM_TYPES])
    return dict(schema='globe700-independent-efi-vm-v1', ram_bytes=ram_bytes, passed=True,
        normalized=normalized, efi_4k=efi, vm_16k=pages, conservative_free_byte_ranges=free,
        conservative_vm_free_ranges=safe, conservative_vm_free_bytes=safe_bytes,
        conservative_vm_free_pages=safe_bytes//VM_PAGE,
        partial_vm_bytes_withheld=sum(b-a for a, b in free)-safe_bytes,
        native_efi_insertion=native,
        native_preliminary_vm_ranges=[v for a,b in native['ranges'] if (v := vm_inward(a,b))],
        native_initialization_executed=False,
        scope='Boot ownership safety only; platform adjustment, pmap allocations, memory tests and VM metadata still pending')


def table_leaves(blob, root):
    """Independent four-level x86 page-table enumeration, including permissions."""
    if root % EFI_PAGE or len(blob) % EFI_PAGE:
        raise ValueError('Invalid table geometry')
    leaves = {}
    def visit(pa, level, prefix, writable, executable, ancestors):
        if pa in ancestors or not root <= pa <= root+len(blob)-EFI_PAGE:
            raise ValueError('Page table cycle or out-of-allocation pointer')
        for n in range(512):
            entry, = struct.unpack_from('<Q',blob,pa-root+n*8)
            if not entry & 1:
                continue
            if level > 1 and entry & 128:
                raise ValueError('Unreviewed huge page')
            address = prefix | (n << (12+9*(level-1)))
            physical = entry & 0x000ffffffffff000
            w = writable and bool(entry & 2)
            x = executable and not bool(entry >> 63)
            if level == 1:
                if address & (1 << 47):
                    address |= 0xffff000000000000
                leaves[address] = dict(physical=physical,writable=w,executable=x)
            else:
                visit(physical,level-1,address,w,x,ancestors|{pa})
    visit(root,4,0,True,True,set())
    return leaves


def verify_table_extension(before, after, root, mappings, quarantine):
    old = table_leaves(before,root)
    new = table_leaves(after,root)
    if any(new.get(va) != value for va,value in old.items()):
        raise ValueError('Previously mapped page changed')
    added = {}
    for m in mappings:
        for offset in range(0,m['size'],EFI_PAGE):
            va=m['va']+offset
            if va in old or va in added:
                raise ValueError('New allocation aliases virtual mapping')
            added[va]=dict(physical=m['pa']+offset,writable=True,executable=False)
    if {va:r for va,r in new.items() if va not in old} != added:
        raise ValueError('New page tables do not exactly match allocations')
    if any(va in new for va in range(quarantine[0],quarantine[1],EFI_PAGE)):
        raise ValueError('Quarantine was mapped')
    old_phys={r['physical'] for r in old.values()}
    added_phys=[r['physical'] for r in added.values()]
    if old_phys.intersection(added_phys) or len(set(added_phys)) != len(added_phys):
        raise ValueError('New allocation aliases physical page')
    return dict(passed=True,existing_pages_unchanged=len(old),new_pages=len(added),
        total_pages=len(new),table_bytes=len(after),quarantine_pages_unmapped=(quarantine[1]-quarantine[0])//EFI_PAGE,
        effective_permissions_checked=True,hardware_page_bytes=EFI_PAGE,vm_page_bytes=VM_PAGE,
        laboratory_dmap_installed=False,native_pmap_bootstrap_executed=False)
