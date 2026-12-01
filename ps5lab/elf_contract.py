"""Bounded ELF64 load-layout inspection, without choosing a Sony boot ABI.

A recoverable PT_LOAD layout and bytes at e_entry do not authenticate the
header, the acquisition history, or an original physical/CPU entry contract.
"""
import hashlib
from pathlib import Path
import struct


class ElfContractError(ValueError):
    pass


def file_offset(loads, address, length=1):
    found = [s for s in loads if s['vaddr'] <= address and
             length >= 0 and address + length <= s['vaddr'] + s['filesz']]
    if len(found) != 1:
        raise ElfContractError('Address is not uniquely file-backed')
    return found[0]['offset'] + address - found[0]['vaddr']


def inspect_elf64(path):
    path = Path(path)
    data = path.read_bytes()
    size = len(data)
    if size < 64:
        raise ElfContractError('Truncated ELF header')
    fields = struct.unpack_from('<16sHHIQQQIHHHHHH', data)
    ident, kind, machine, version, entry, phoff, shoff, flags, ehsize, phsize, phnum, shsize, shnum, shstr = fields
    if ident[:7] != b'\x7fELF\x02\x01\x01' or machine != 62 or version != 1:
        raise ElfContractError('Not ELF64 little-endian x86-64 version 1')
    if ehsize != 64 or phsize != 56 or not 1 <= phnum <= 1024 or phoff < ehsize or phoff + phsize * phnum > size:
        raise ElfContractError('Invalid program header table')
    if shnum and (shsize != 64 or not shoff or shoff + shsize * shnum > size or shstr >= shnum):
        raise ElfContractError('Invalid section header table')
    warnings = []
    if not shnum and shoff:
        warnings.append('Extended section numbering not interpreted')
    rows = []
    for i in range(phnum):
        values = struct.unpack_from('<II6Q', data, phoff + i * phsize)
        r = dict(zip(('type','flags','offset','vaddr','paddr','filesz','memsz','align'), values), index=i)
        if r['filesz'] and r['offset'] + r['filesz'] > size:
            raise ElfContractError('Program file extent exceeds input')
        if r['type'] == 1:
            if not r['memsz'] or r['filesz'] > r['memsz'] or r['vaddr'] + r['memsz'] > 1 << 64 or r['flags'] & ~7:
                raise ElfContractError('Invalid PT_LOAD memory extent/permissions')
            align = r['align']
            if align > 1 and (align & (align - 1) or (r['vaddr'] - r['offset']) % align):
                raise ElfContractError('Invalid PT_LOAD alignment')
            if r['flags'] & 3 == 3:
                warnings.append(f"PT_LOAD {i} declares writable executable memory")
            r.update(permissions=''.join(c if r['flags'] & bit else '-' for bit,c in ((4,'R'),(2,'W'),(1,'X'))),
                     sha256=hashlib.sha256(data[r['offset']:r['offset']+r['filesz']]).hexdigest(),
                     zero_fill_bytes=r['memsz']-r['filesz'])
        rows.append(r)
    loads = [r for r in rows if r['type'] == 1]
    if not loads:
        raise ElfContractError('No PT_LOAD segments')
    for i,a in enumerate(loads):
        for b in loads[i+1:]:
            if a['vaddr'] < b['vaddr'] + b['memsz'] and b['vaddr'] < a['vaddr'] + a['memsz']:
                raise ElfContractError('Overlapping PT_LOAD virtual extents')
            if a['filesz'] and b['filesz'] and a['offset'] < b['offset'] + b['filesz'] and b['offset'] < a['offset'] + a['filesz']:
                raise ElfContractError('Overlapping PT_LOAD file extents')
    entry_loads = [s for s in loads if s['flags'] & 1 and s['vaddr'] <= entry < s['vaddr'] + s['filesz']]
    if len(entry_loads) != 1:
        raise ElfContractError('e_entry is not uniquely file-backed and executable')
    entry_offset = file_offset(loads, entry)
    for ph in (r for r in rows if r['type'] == 6):
        if ph['filesz'] != phnum * phsize or ph['offset'] != phoff or not any(
                s['offset'] <= phoff and phoff + phnum * phsize <= s['offset'] + s['filesz'] and
                ph['vaddr'] == s['vaddr'] + phoff - s['offset'] for s in loads):
            warnings.append('PT_PHDR does not describe a covered program header table')
    dynamic = []
    relas = []
    invalid_relocation_targets = 0
    for dyn in (r for r in rows if r['type'] == 2):
        if dyn['filesz'] % 16 or dyn['filesz'] > 1 << 20:
            raise ElfContractError('Invalid dynamic table length')
        if file_offset(loads, dyn['vaddr'], dyn['filesz']) != dyn['offset']:
            raise ElfContractError('Dynamic file and virtual extents disagree')
        for tag,value in struct.iter_unpack('<qQ', data[dyn['offset']:dyn['offset']+dyn['filesz']]):
            dynamic.append(dict(tag=tag,value=value))
            if tag == 0:
                break
        else:
            raise ElfContractError('Unterminated dynamic table')
        tags = {r['tag']: r['value'] for r in dynamic}
        if tags.get(8):
            if tags.get(9) != 24 or tags[8] % 24 or tags[8] > 64 << 20 or 7 not in tags:
                raise ElfContractError('Invalid RELA table length/stride')
            offset = file_offset(loads, tags[7], tags[8])
            for target,info,addend in struct.iter_unpack('<QQq', data[offset:offset+tags[8]]):
                covered = any(s['vaddr'] <= target and target + 8 <= s['vaddr'] + s['memsz'] for s in loads)
                invalid_relocation_targets += not covered
                relas.append(dict(target=target,type=info & 0xffffffff,symbol=info >> 32,
                                  addend=addend,target_in_declared_load_memory=covered))
    if invalid_relocation_targets:
        warnings.append(f'{invalid_relocation_targets} RELA targets outside all declared PT_LOAD memory')
    if any(s['paddr'] + s['memsz'] > 1 << 52 for s in loads):
        warnings.append('Declared p_paddr exceeds 52-bit physical address space; no direct RAM map established')
    return dict(schema='ps5lab-elf64-load-contract-v1',path=str(path.resolve()),bytes=size,
        sha256=hashlib.sha256(data).hexdigest(),type=kind,machine=machine,osabi=ident[7],abi_version=ident[8],
        entry=entry,entry_file_offset=entry_offset,entry_load_index=entry_loads[0]['index'],
        entry_prefix_hex=data[entry_offset:entry_offset+64].hex(),
        section_header_count=shnum,program_headers=rows,pt_load_layout_verified=True,
        ancillary_warnings=warnings,dynamic=dynamic,relocations=relas,
        invalid_relocation_target_count=invalid_relocation_targets,
        relocation_targets_covered=not invalid_relocation_targets,
        physical_load_contract_verified=False,cpu_handoff_verified=False,original_header_authenticated=False)


def staging_plan(contract, origin=0x10000000, ram_bytes=512 << 20):
    """Explicit laboratory placement, never an inferred Sony physical map.

    Does not relocate pointers, create page tables, set PC or permit execution.
    """
    if contract.get('pt_load_layout_verified') is not True:
        raise ElfContractError('Verified PT_LOAD layout required')
    loads = [s for s in contract['program_headers'] if s['type'] == 1]
    if not loads or origin < 1 << 20 or origin % 4096 or ram_bytes > 4 << 30:
        raise ElfContractError('Unsafe staging bounds')
    low = min(s['vaddr'] for s in loads)
    plan = []
    for s in loads:
        address = origin + s['vaddr'] - low
        if address < origin or address + s['memsz'] > ram_bytes:
            raise ElfContractError('Staging exceeds laboratory RAM')
        plan.append(dict(index=s['index'],source_offset=s['offset'],file_bytes=s['filesz'],
            memory_bytes=s['memsz'],zero_fill_bytes=s['zero_fill_bytes'],source_sha256=s['sha256'],
            link_vaddr=s['vaddr'],declared_paddr=s['paddr'],staging_physical=address,
            permissions=s['permissions']))
    return dict(origin=origin,link_origin=low,ram_bytes=ram_bytes,segments=plan,
        address_policy='Laboratory staging offsets only; not Sony physical addresses or a boot contract',
        relocations_applied=False,page_tables_created=False,cpu_pc_set=False,execution_permitted=False)
