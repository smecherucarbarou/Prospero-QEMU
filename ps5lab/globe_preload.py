"""Explicit guest-specific preload allocation, separate from PT_LOAD and RELA.

No missing Sony region is created. All disputed relocation extents are kept
unmapped; new loader allocations start after the known pointer-address ceiling.
"""
import hashlib
import json
import re
import struct

from .elf_contract import file_offset,staging_plan
from .globe_handoff import laboratory_words,physical_to_kernel,kernel_to_physical
from .globe_entry_probe import TABLES,NX,walk
from .efi_guest_map import build_efi,PAGE
from .preload_metadata import parse_preload,parse_efi_map
from .boot_ownership import validate_preload_layout
from .efi_vm import validate_native_efi

CR3_ARENA_RESERVATION=dict(start=0x260000,end=0x2a0000,efi_type=0,
    role='Explicit non-reclaimable native CR3 compatibility table arena')


def record(tag,payload):
    return struct.pack('<II',tag,len(payload))+payload+bytes((-len(payload))%8)


def validate_native_cr3_reservation(plan,payload):
    reservation=plan.get('native_cr3_arena_reservation')
    if reservation is None:return None
    if reservation!=CR3_ARENA_RESERVATION or reservation not in plan['physical_reservations']:
        raise ValueError('Native CR3 EFI reservation contract differs')
    if hashlib.sha256(payload).hexdigest()!=plan['preload_sha256']:
        raise ValueError('Native CR3 EFI preload bytes differ')
    records,_=parse_preload(payload,0,len(payload))
    maps=[r['payload'] for r in records if r['tag']==0x9004]
    if len(maps)!=1:raise ValueError('Native CR3 EFI map is not unique')
    entries=parse_efi_map(maps[0])['entries']
    covering=[r for r in entries if r['physical']<=reservation['start'] and reservation['end']<=r['end']]
    if len(covering)!=1 or covering[0]['type']!=0:raise ValueError('Native CR3 arena is not reserved in EFI wire bytes')
    arena=plan.get('cr3_table_arena')
    if arena and (arena['pa'],arena['pa']+arena['size'])!=(reservation['start'],reservation['end']):
        raise ValueError('Native CR3 EFI reservation differs from actual arena')
    return dict(reservation=reservation,wire_entry=covering[0],preload_sha256=plan['preload_sha256'],
                scope='Experimental reservation for existing emulator-owned page tables, not Sony firmware metadata')


def map_ranges(tables,mapping,ranges):
    blob=bytearray(tables);result=dict(mapping)
    def allocate():
        address=TABLES+len(blob);blob.extend(bytes(PAGE));return address
    for r in ranges:
        va=r['va'];pa=r['pa'];size=r['size']
        if va%PAGE or pa%PAGE or size%PAGE or size<1:raise ValueError('Invalid mapping range')
        def canonical(v):return 0<=v<0x800000000000 or 0xffff800000000000<=v<1<<64
        if not canonical(va) or not canonical(va+size-1) or not 0<=pa<pa+size<=1<<52:
            raise ValueError('Mapping exceeds canonical or physical address space')
        if any(pa<old['pa']+PAGE and old['pa']<pa+size for old in result.values()):
            raise ValueError('Physical allocation aliases an existing mapping')
        for off in range(0,size,PAGE):
            v=va+off;p=pa+off
            if v in result:raise ValueError('Mapping overlaps existing page')
            current=TABLES
            for shift in (39,30,21):
                at=current-TABLES+((v>>shift)&511)*8;entry=struct.unpack_from('<Q',blob,at)[0]
                if not entry:
                    entry=allocate()|3;struct.pack_into('<Q',blob,at,entry)
                if entry&128:raise ValueError('Unexpected huge-page alias')
                current=entry&0x000ffffffffff000
            at=current-TABLES+((v>>12)&511)*8
            if struct.unpack_from('<Q',blob,at)[0]:raise ValueError('PTE already owned')
            struct.pack_into('<Q',blob,at,p|3|NX)
            result[v]=dict(pa=p,writable=True,executable=False,role=r['role'])
    return bytes(blob),result


def observed_mmio(mtree):
    views=re.split(r'^FlatView #[0-9]+\s*$',mtree,flags=re.M)
    matches=[v for v in views if 'AS "memory", root: system' in v]
    if len(matches)!=1:raise ValueError('System memory FlatView is not unique')
    first=matches[0];rows=[]
    for match in re.finditer(r'^\s+([0-9a-f]+)-([0-9a-f]+) \(prio [^,]+, i/o\): ([^\r\n]+)',first,re.M):
        start=int(match[1],16)&~4095;end=(int(match[2],16)+4096)&~4095
        rows.append(dict(start=start,end=end,efi_type=11,role='Observed MMIO: '+match[3].strip()))
    if {r['role'].split(': ')[1] for r in rows}!={'ioapic','hpet','apic-msi'}:raise ValueError('Unexpected MMIO topology')
    return rows


def prepare_preload(contract,data,ram_profile,mtree,*,reserve_native_cr3_arena=False):
    plan=staging_plan(contract);words=laboratory_words(plan)
    loads=[s for s in contract['program_headers'] if s['type']==1];rs=contract['relocations']
    low=min(s['vaddr'] for s in loads);end=max(s['vaddr']+s['memsz'] for s in loads)
    # Quarantine covers every known relocation destination and pointer address,
    # without pretending to recover the target objects or map that area.
    bound=max(end,max(r['target']+8 for r in rs),max((r['addend']&((1<<64)-1))+1 for r in rs))
    bound=(bound+4095)&~4095
    env_pa=kernel_to_physical(bound,words['window_word'],words['physical_delta'])
    module_pa=env_pa+PAGE;free_pa=module_pa+PAGE
    stack_pages=struct.unpack_from('<I',data,file_offset(loads,0xffffffff820c8598,4))[0]
    if not 1<=stack_pages<=16:raise ValueError('Unreviewed native stack request')
    stack_bytes=stack_pages<<14
    def lea_target(va,prefix):
        at=file_offset(loads,va,7)
        if data[at:at+3]!=bytes.fromhex(prefix):raise ValueError('Native DPCPU extent instruction changed')
        return va+7+struct.unpack_from('<i',data,at+3)[0]
    dpcpu_start=lea_target(0xffffffff806e48c3,'488d35')
    dpcpu_end=lea_target(0xffffffff806e48ca,'488d15')
    dpcpu_bytes=(dpcpu_end-dpcpu_start+0x3fff)&~0x3fff
    if not 0<dpcpu_bytes<=0x10000:raise ValueError('Unbounded native DPCPU template')
    ram=ram_profile['memory_size_summary']['base-memory']
    if (ram!=512<<20 and not ram_profile.get('experimental_large_ram')) or free_pa+stack_bytes>=ram:raise ValueError('Guest RAM/allocations invalid')
    plan['ram_bytes']=ram
    image_end_pa=kernel_to_physical(end,words['window_word'],words['physical_delta'])
    image_page_end=(image_end_pa+4095)&~4095
    reservations=[
        dict(start=0,end=0x100000,efi_type=0,role='BIOS, Multiboot, low scalar page and laboratory stack'),
        dict(start=0x100000,end=0x101000,efi_type=2,role='Source-built laboratory loader'),
        dict(start=TABLES,end=TABLES+0x40000,efi_type=2,role='Reserved page-table capacity'),
        dict(start=plan['origin'],end=image_page_end,efi_type=2,role='Original declared kernel footprint'),
        dict(start=image_page_end,end=env_pa,efi_type=0,role='Unmapped disputed RELA suffix; no recovered bytes'),
        dict(start=env_pa,end=free_pa+stack_bytes+dpcpu_bytes,efi_type=2,role='Explicit environment, preload, native stack and DPCPU allocation')]
    mmio=observed_mmio(mtree);reservations+=mmio
    if reserve_native_cr3_arena:
        from .efi_vm import flatview
        arena=CR3_ARENA_RESERVATION
        if not any(r['type']==1 and r['base']<=arena['start'] and arena['end']<=r['end'] for r in ram_profile['e820']):
            raise ValueError('Native CR3 arena reservation lacks measured usable RAM')
        if not any(r['kind']=='ram' and r['name'].split()[0]=='pc.ram' and r['start']<=arena['start']
                   and arena['end']<=r['end'] for r in flatview(mtree)):
            raise ValueError('Native CR3 arena reservation lacks measured pc.ram backing')
        reservations.append(dict(arena))
    efi,descriptors=build_efi(ram_profile['e820'],ram,reservations,allow_high_ram=ram_profile.get('experimental_large_ram',False))
    # Native insertion has finite capacity and silently tolerates overlaps.
    # Check wire geometry/arithmetic independently before preparing any guest.
    validate_native_efi(efi)
    info=[(1,b'kernel\0'),(2,b'elf kernel\0'),(3,struct.pack('<Q',plan['origin'])),
          (4,struct.pack('<Q',end-low)),(0x9004,efi),(0x8008,struct.pack('<Q',free_pa)),
          (0x8006,struct.pack('<Q',env_pa)),(0x8002,data[:64]),
          (0x8005,struct.pack('<Q',next(s['vaddr'] for s in contract['program_headers'] if s['type']==2)))]
    payload=b''.join(record(tag,value) for tag,value in info)+bytes(8)
    if len(payload)>PAGE:raise ValueError('Preload exceeds its reserved page')
    rows,size=parse_preload(payload,0,len(payload));parse_efi_map(next(r['payload'] for r in rows if r['tag']==0x9004))
    module_va=physical_to_kernel(module_pa,words['window_word'],words['physical_delta'])
    env_va=physical_to_kernel(env_pa,words['window_word'],words['physical_delta'])
    stack_va=physical_to_kernel(free_pa,words['window_word'],words['physical_delta'])
    ranges=[dict(va=env_va,pa=env_pa,size=PAGE,role='Empty laboratory boot environment'),
            dict(va=module_va,pa=module_pa,size=PAGE,role='Explicit guest-specific preload records'),
            dict(va=stack_va,pa=free_pa,size=stack_bytes,role='Stack bytes requested by original kernel constant'),
            dict(va=stack_va+stack_bytes,pa=free_pa+stack_bytes,size=dpcpu_bytes,role='DPCPU allocation derived from native template extent and 16 KiB rounding')]
    pending=[r for r in rs if not r['target_in_declared_load_memory']]
    for r in ranges:
        if any(r['va']<x['target']+8 and x['target']<r['va']+r['size'] for x in pending):raise ValueError('Allocation overlaps unresolved RELA target')
    result=dict(experimental_large_ram=ram_profile.get('experimental_large_ram',False),schema='globe700-guest-preload-plan-v1',words=words,segment_mapping=plan,ram_bytes=ram,
        old_unmapped_module_va=0xffffffff846da000,module_page=module_pa,module_va=module_va,
        module_pfn=module_pa>>12,end_pfn=free_pa>>12,reservation_end=free_pa,stack_top=0x70fe0,
        environment_pa=env_pa,environment_va=env_va,stack_va=stack_va,stack_bytes=stack_bytes,
        dpcpu_template_start=dpcpu_start,dpcpu_template_end=dpcpu_end,dpcpu_allocation_bytes=dpcpu_bytes,
        quarantine_va_start=(end+4095)&~4095,quarantine_va_end=bound,
        quarantine_pa_start=image_page_end,quarantine_pa_end=env_pa,
        mappings=ranges,efi_descriptors=descriptors,physical_reservations=reservations,
        preload_bytes=len(payload),preload_sha256=hashlib.sha256(payload).hexdigest(),
        relocated_original_sony_metadata=False,all_original_relocations_retained_for_audit=True,
        relocations_applied_to_guest=False,external_suffix_mapped=False,original_pt_load_extended=False)
    validate_preload_layout(contract,result)
    if reserve_native_cr3_arena:result['native_cr3_arena_reservation']=dict(CR3_ARENA_RESERVATION)
    validate_native_cr3_reservation(result,payload)
    return result,payload
