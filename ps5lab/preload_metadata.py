"""Bounded read-only parsers for the metadata consumed by this kernel.

Wire grammar is corroborated by native Globe instructions and public FreeBSD
sources. Parsing runtime metadata does not authenticate its acquisition or
make its addresses/EFI topology valid for another machine.
"""
import struct


def parse_preload(data,offset,max_bytes=4096):
    if offset<0 or max_bytes<8 or offset+max_bytes>len(data):raise ValueError('Preload extent unavailable')
    at=offset;end=offset+max_bytes;records=[]
    for _ in range(256):
        if at+8>end:raise ValueError('Truncated preload header')
        tag,size=struct.unpack_from('<II',data,at)
        if tag==0:
            if size:raise ValueError('Invalid preload terminator')
            return records,at+8-offset
        next_at=at+((size+15)&~7)
        if at+8+size>end or next_at>end:raise ValueError('Preload payload exceeds bound')
        records.append(dict(tag=tag,size=size,offset=at-offset,payload=data[at+8:at+8+size]))
        at=next_at
    raise ValueError('Too many preload records')


def parse_efi_map(payload):
    # Globe's actual consumer at 0xffffffff80bcdeb2 starts entries at +0x20.
    if len(payload)<32:raise ValueError('Truncated EFI map header')
    size,stride,version=struct.unpack_from('<QQI',payload)
    if version!=1 or not 40<=stride<=256 or stride%8 or size%stride or size+32!=len(payload):
        raise ValueError('Unsupported EFI map geometry')
    entries=[]
    for off in range(32,len(payload),stride):
        kind,_,phys,virt,pages,attr=struct.unpack_from('<II4Q',payload,off)
        if phys%4096 or phys+pages*4096>1<<64:raise ValueError('Invalid EFI physical extent')
        entries.append(dict(type=kind,physical=phys,virtual=virt,pages=pages,attributes=attr,end=phys+pages*4096))
    ordered=sorted((e for e in entries if e['pages']),key=lambda e:e['physical'])
    if any(a['end']>b['physical'] for a,b in zip(ordered,ordered[1:])):raise ValueError('Overlapping EFI extents')
    return dict(memory_size=size,descriptor_size=stride,descriptor_version=version,entries=entries)
