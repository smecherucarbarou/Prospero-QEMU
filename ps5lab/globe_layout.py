"""Read-only relocation geometry and bounded bootstrap dataflow checks.

A range large enough for relocation writes is only a lower bound. In
particular, nonzero pointer initializers outside PT_LOAD are not recovered
by allocating more zero-filled BSS. No image/header/relocation is modified.
"""
from collections import Counter
import struct

MASK = (1 << 64) - 1


def covered(loads, address, size=8, file_backed=False):
    if size < 1 or address < 0 or address + size > 1 << 64:
        return False
    key = 'filesz' if file_backed else 'memsz'
    return any(s['vaddr'] <= address and address + size <= s['vaddr'] + s[key]
               for s in loads)


def relocation_geometry(contract):
    loads = [s for s in contract['program_headers'] if s['type'] == 1]
    if not loads:
        raise ValueError('PT_LOAD required')
    rs = contract['relocations']
    if any(r['type'] != 8 or r['symbol'] != 0 for r in rs):
        raise ValueError('Only symbol-free x86-64 RELATIVE records supported')
    if any(r['target'] < 0 or r['target'] + 8 > 1 << 64 for r in rs):
        raise ValueError('Relocation write wraps address space')
    end = max(s['vaddr'] + s['memsz'] for s in loads)
    outside = [r for r in rs if not covered(loads, r['target'])]
    page_end = (end + 4095) & ~4095
    max_write = max((r['target'] + 8 for r in outside), default=end)
    addends_outside = [r for r in rs if not covered(loads, r['addend'] & MASK, 1)]
    return dict(total=len(rs), declared_end=end, page_rounded_end=page_end,
        outside_count=len(outside), first_outside=outside[0]['target'] if outside else None,
        maximum_write_end=max_write, minimum_extra_write_bytes=max(0, max_write-end),
        still_outside_after_4k_rounding=sum(r['target'] + 8 > page_end for r in outside),
        outside_pointer_addends=len(addends_outside),
        maximum_pointer_addend=max((r['addend'] & MASK for r in addends_outside), default=None),
        outside_target_gaps=dict(Counter(b['target']-a['target'] for a,b in zip(outside,outside[1:]))),
        all_outside_at_or_after_declared_end=all(r['target'] >= end for r in outside),
        nonzero_initializers_outside=sum(bool(r['addend']) for r in outside),
        size_extension_is_complete_repair=False, original_modified=False)


def pointer_correspondence(data, relas, ro_base, adjustment, limit=8):
    """Vote on slides using pointer values at a *specified* correspondence.

    Exclude zero, -1 and non-kernel pointers. Report evidence, not an
    authenticated capture base. No relocation writes are performed.
    """
    votes = Counter()
    for r in relas:
        at = r['target'] - ro_base + adjustment
        if not 0 <= at <= len(data)-8:
            continue
        value = struct.unpack_from('<Q', data, at)[0]
        addend = r['addend'] & MASK
        if 0xffffffff80000000 <= value < 0xfffffffffffff000 and 0xffffffff80000000 <= addend < 0xfffffffffffff000:
            votes[(value-addend) & MASK] += 1
    return [dict(slide=k, count=n) for k,n in votes.most_common(limit)]


def prefix_plan(contract, entry_rows, init_rows, stack_top=0x70fe0):
    """Admit only the statically bounded prefix, before any low metadata read.

    Page numbers describe lab reservations. They are not original Sony values;
    their full meanings remain hypotheses until the original loader is known.
    """
    loads = [s for s in contract['program_headers'] if s['type'] == 1]
    origin = 0x10000000
    low = min(s['vaddr'] for s in loads)
    end = origin + max(s['vaddr'] + s['memsz'] for s in loads) - low
    module_page = (end + 4095) & ~4095
    if stack_top % 16 or not 0x70080 <= stack_top <= 0x70ff0:
        raise ValueError('Stack/argument bounds or alignment invalid')
    if module_page + 4096 > 512 << 20:
        raise ValueError('Lab reservation exceeds RAM')
    rows = entry_rows + init_rows
    if not rows or any(not covered(loads,r['rip'],len(bytes.fromhex(r['bytes_hex'])),True) for r in rows):
        raise ValueError('Prefix must be original file-backed code')
    return dict(stack_top=stack_top, module_page=module_page,
        module_pfn=module_page >> 12, end_pfn=(module_page+4096) >> 12,
        reservation_end=module_page+4096, admitted_instruction_count=len(rows),
        stop_before=0xffffffff80bc908e, unknown_low_metadata_mapped=False,
        sony_argument_values_authenticated=False, relocation_writes_permitted=False,
        layout_extension_applied=False, argument_pointers_dereferenced=False,
        full_kernel_initialization_demonstrated=False)
