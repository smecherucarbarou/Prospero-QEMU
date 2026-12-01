"""Build experimental EFI descriptors from observed BIOS E820 and reservations.

The source is this QEMU guest, not the Sony runtime map. Free ranges are
rounded inward, reserved ranges outward, with reserved precedence per page.
"""
import struct
from .boot_ownership import disjoint_ranges

PAGE=4096


def parse_e820(raw):
    rows=[];at=0
    while at<len(raw):
        if at+4>len(raw):raise ValueError('Short E820 length')
        size=struct.unpack_from('<I',raw,at)[0]
        if not 20<=size<=256 or at+4+size>len(raw):raise ValueError('Invalid E820 record extent')
        base,length,kind=struct.unpack_from('<QQI',raw,at+4)
        if not length or base+length>1<<64:raise ValueError('Invalid E820 physical extent')
        rows.append(dict(base=base,length=length,type=kind,end=base+length));at+=size+4
    if not rows:raise ValueError('Empty E820 map')
    ordered=sorted(rows,key=lambda x:x['base'])
    if any(a['end']>b['base'] for a,b in zip(ordered,ordered[1:])):raise ValueError('Overlapping E820 ranges')
    return rows


def build_efi(e820,ram_bytes,reservations,*,allow_high_ram=False):
    ceiling=32<<30 if allow_high_ram else 2<<30
    if ram_bytes%PAGE or not 16<<20<=ram_bytes<=ceiling:raise ValueError('Unsupported bounded RAM guest')
    if allow_high_ram and sum(x['length'] for x in e820 if x['type']==1)>ram_bytes:raise ValueError('Usable E820 exceeds actual RAM capacity')
    # Matching EFI types do not mean two loader allocations share ownership.
    disjoint_ranges(reservations)
    intervals=[]
    for row in e820:
        if row['type']==1:
            start=(row['base']+PAGE-1)&~(PAGE-1);end=row['end']&~(PAGE-1)
            if start<end and end>ram_bytes and not allow_high_ram:raise ValueError('E820 advertises RAM beyond QMP memory')
            if start<end:intervals.append((start,end,0,7,8,'Observed E820 usable RAM'))
    # Non-RAM physical extents remain reserved even if their partial pages
    # touch a RAM range. Type 11 is used only for explicitly observed MMIO.
    types={2:0,3:9,4:10,5:8}
    for row in e820:
        if row['type']==1:continue
        if row['type'] not in types:raise ValueError('Unknown E820 memory kind')
        start=row['base']&~(PAGE-1);end=(row['end']+PAGE-1)&~(PAGE-1)
        intervals.append((start,end,1,types[row['type']],8 if end<=ram_bytes else 1,'Observed E820 reserved/ACPI extent'))
    for row in reservations:
        start=row['start'];end=row['end'];kind=row.get('efi_type',0)
        if start%PAGE or end%PAGE or start>=end:raise ValueError('Unaligned reservation')
        if kind!=11 and end>ram_bytes and not allow_high_ram:raise ValueError('Reservation beyond actual guest RAM')
        if kind==2 and not any(r['type']==1 and r['base']<=start and end<=r['end'] for r in e820):
            raise ValueError('Loader allocation is not backed by usable guest RAM')
        intervals.append((start,end,2,kind,1 if kind==11 else 8,row['role']))
    descriptors=[]
    boundaries=sorted({point for r in intervals for point in r[:2]})
    for at,end in zip(boundaries,boundaries[1:]):
        covering=[r for r in intervals if r[0]<=at and end<=r[1]]
        if not covering:continue
        priority=max(r[2] for r in covering);selected=[r for r in covering if r[2]==priority]
        if len({r[3:5] for r in selected})!=1:raise ValueError('Conflicting reservations')
        _,_,_,kind,attrs,role=selected[-1]
        if descriptors and descriptors[-1]['end']==at and (descriptors[-1]['type'],descriptors[-1]['attributes'],descriptors[-1]['role'])==(kind,attrs,role):
            descriptors[-1]['pages']+=(end-at)//PAGE;descriptors[-1]['end']=end
        else:descriptors.append(dict(type=kind,physical=at,virtual=0,pages=(end-at)//PAGE,attributes=attrs,end=end,role=role))
    for d in descriptors:
        if d['type']==7 and d['end']>ram_bytes and not allow_high_ram:raise ValueError('Conventional RAM extends outside guest RAM')
    raw=b''.join(struct.pack('<II4Q',d['type'],0,d['physical'],0,d['pages'],d['attributes'])+bytes(8) for d in descriptors)
    payload=struct.pack('<QQI',len(raw),48,1)+bytes(12)+raw
    return payload,descriptors
