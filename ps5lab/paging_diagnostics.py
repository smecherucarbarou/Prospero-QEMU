"""Read-only audit of the Globe loader's declared, generated and captured paging."""

import struct

from .boot_ownership import disjoint_ranges
from .efi_guest_map import build_efi
from .efi_vm import validate_native_efi
from .early_paging import PhysicalCapture, audit_allocations, geometry, inventory
from .globe_entry_probe import STACK, TABLES, make_tables
from .globe_handoff import LOW_PAGE, add_low_mapping
from .globe_preload import map_ranges
from .paging_harness import PAGE, diagnose


def paging_features(profile):
    extended = {r['leaf']: r for r in profile['rows'] if r['subleaf'] == 0}
    if extended[0x80000000]['eax'] < 0x80000008:
        raise ValueError('Captured CPUID lacks MAXPHYADDR')
    return extended[0x80000008]['eax'] & 0xff, bool(extended[0x80000001]['edx'] & (1 << 26))


def contract_pages(plan, loader_size):
    """Derive expected leaf ownership from allocations, independently of PTE generation."""
    regions = [(0, 0, PAGE, True, False, 'BDA observation'),
               (STACK, STACK, PAGE, True, False, 'Transition stack'),
               (LOW_PAGE, LOW_PAGE, PAGE, True, False, 'Bootstrap scalars'),
               (0x100000, 0x100000, loader_size, False, True, 'Mode transition loader')]
    regions += [(s['link_vaddr'], s['staging_physical'], s['memory_bytes'], 'W' in s['permissions'],
                 'X' in s['permissions'], f"PT_LOAD {s['index']}") for s in plan['segment_mapping']['segments']]
    regions += [(r['va'], r['pa'], r['size'], True, False, r['role']) for r in plan['mappings']]
    expected = {}
    for va, pa, size, writable, executable, role in regions:
        if va % PAGE or pa % PAGE or size <= 0:
            raise ValueError(f'Invalid allocation geometry for {role}')
        for offset in range(0, size, PAGE):
            if va + offset in expected:
                raise ValueError(f'Overlapping expected mappings at VA {va + offset:#x}')
            expected[va + offset] = dict(pa=pa + offset, writable=writable, executable=executable, role=role)
    return regions, expected


def validate_loader_paging(tables, plan, loader_size, state, width, e820, *,
                           generated_mapping=None, support_1g=True):
    """Compare CPU-reachable PTEs with loader allocations. Never construct a mapping here."""
    _, _, root = geometry(state, width)
    if root != TABLES or not tables or len(tables) % PAGE:
        raise ValueError(f'Invalid loader paging root or capture length (CR3={state["cr3"]:#x})')
    reservations = disjoint_ranges(plan['physical_reservations'])
    usable = [(r['base'], r['end']) for r in e820 if r['type'] == 1]
    table_end = root + len(tables)
    arena = next((r for r in reservations if r['efi_type'] == 2 and r['start'] == root), None)
    if arena is None or table_end > arena['end']:
        raise ValueError(f'Page tables {root:#x}..{table_end:#x} exceed their physical reservation')
    if not any(a <= root and table_end <= b for a, b in usable):
        raise ValueError('Page tables are outside measured usable RAM')
    capture = PhysicalCapture([(root, tables)])
    census = inventory(capture.read, state, width, support_1g=support_1g)
    if census['table_pages'] != list(range(root, table_end, PAGE)):
        raise ValueError('Reserved table bytes contain a page unreachable from CR3')
    regions, expected = contract_pages(plan, loader_size)
    actual = {r['va']: r for r in census['leaves']}
    for description, discrepancy in (('Unexpected', actual.keys() - expected.keys()),
                                     ('Missing', expected.keys() - actual.keys())):
        if discrepancy:
            raise ValueError(f'{description} virtual leaf at {min(discrepancy):#x}')
    seen_physical = set()
    for va, got in actual.items():
        want = expected[va]
        pa = got['pa']
        flags = ('writable', 'executable', 'user')
        got_flags = tuple(got[k] for k in flags)
        want_flags = (want['writable'], want['executable'], False)
        if (pa, got['size'], got_flags) != (want['pa'], PAGE, want_flags):
            raise ValueError(f'Physical address or permissions differ at VA {va:#x} ({want["role"]}): '
                             f'PA {pa:#x}, size {got["size"]:#x}, RW/X/U {got_flags}; '
                             f'expected PA {want["pa"]:#x}, size {PAGE:#x}, RW/X/U {want_flags}')
        if pa in seen_physical:
            raise ValueError(f'Physical page {pa:#x} has multiple virtual owners (VA {va:#x})')
        seen_physical.add(pa)
        if not 0 <= pa < pa + PAGE <= plan['ram_bytes'] or not any(a <= pa and pa + PAGE <= b for a, b in usable):
            raise ValueError(f'VA {va:#x} maps PA {pa:#x} outside measured usable RAM')
        owner = next((r for r in reservations if r['start'] <= pa and pa + PAGE <= r['end']), None)
        low_alias = va == pa and va in (0, STACK, LOW_PAGE)
        if owner is None or (owner['efi_type'] != 2 and not low_alias) or root <= pa < arena['end']:
            raise ValueError(f'VA {va:#x} maps PA {pa:#x} without a permitted reservation')
    if generated_mapping is not None:
        def signature(page):
            return page['pa'], page['writable'], page['executable']
        if generated_mapping.keys() != expected.keys():
            raise ValueError('Builder mapping records disagree with the loader allocation set')
        for va, entry in generated_mapping.items():
            if signature(entry) != signature(expected[va]):
                raise ValueError(f'Builder mapping record disagrees at VA {va:#x}')
    forbidden = [(plan['quarantine_pa_start'], plan['quarantine_pa_end'])]
    ownership = audit_allocations(census['leaves'], expected, usable, forbidden)
    holes = [(plan['quarantine_va_start'], plan['quarantine_va_end']),
             (plan['old_unmapped_module_va'], plan['old_unmapped_module_va'] + PAGE)]
    for start, end in holes:
        if any(start <= va < end for va in actual):
            raise ValueError(f'Unexpected leaf in intentionally unmapped VA range {start:#x}..{end:#x}')
    efi, descriptors = build_efi(e820, plan['ram_bytes'], reservations,allow_high_ram=plan.get('experimental_large_ram',False))
    validate_native_efi(efi)
    if descriptors != plan['efi_descriptors']:
        raise ValueError('EFI descriptors disagree with measured RAM and physical reservations')
    return dict(passed=True, cr3=state['cr3'], entries_examined=census['entries_examined'],
                table_pages=len(census['table_pages']), ownership=ownership, unmapped_ranges=holes,
                guest_ram_bytes=plan['ram_bytes'], usable_ram_ranges=usable,
                physical_reservations=reservations, efi_descriptor_count=len(descriptors),
                mapped_ranges=[dict(va=va, pa=pa, size=size, writable=w, executable=x, role=role)
                               for va, pa, size, w, x, role in regions])


def compare_tables(initial, observed):
    """Admit only monotonic hardware Accessed and Dirty updates on present entries."""
    if len(initial) != len(observed) or len(initial) % PAGE:
        raise ValueError('Initial and observed table captures have different geometry')
    changes = 0
    for n, ((before,), (after,)) in enumerate(zip(struct.iter_unpack('<Q', initial),
                                                   struct.iter_unpack('<Q', observed))):
        if before == after:
            continue
        if not before & 1 or not after & 1 or (before ^ after) & ~0x60 or before & ~after & 0x60:
            raise ValueError(f'Non-hardware mapping change at PA {TABLES + 8 * n:#x}: {before:#x} -> {after:#x}')
        changes += 1
    return changes


def audit_saved_loader(plan, loader_size, initial, observed, state, width, e820, address, size,
                       *, support_1g=True):
    generated, mapping = make_tables(plan['segment_mapping'], loader_size)
    generated, mapping = add_low_mapping(generated, mapping)
    generated, mapping = map_ranges(generated, mapping, plan['mappings'])
    if generated != initial:
        raise ValueError('Regenerated initial tables differ from the saved launch input')
    changed = compare_tables(initial, observed)
    audit = validate_loader_paging(observed, plan, loader_size, state, width, e820,
                                   generated_mapping=mapping, support_1g=support_1g)
    context = dict(cpl=state['cs'] & 3, support_1g=support_1g)
    before = diagnose([(TABLES, initial)], state, width, address, size, **context)
    after = diagnose([(TABLES, observed)], state, width, address, size, **context)
    return dict(initial_bytes_match=True, hardware_ad_entries_changed=changed, loader_audit=audit,
                initial_walk=before, captured_walk=after)
