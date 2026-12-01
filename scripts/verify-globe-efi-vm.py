"""Rebuild current preload offline, independently check captured RAM and ownership."""
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL, EXPECTED, make_tables, TABLES
from ps5lab.globe_preload import prepare_preload, map_ranges
from ps5lab.globe_handoff import add_low_mapping
from ps5lab.harness import ROOT, sha256, write_json, tool
from ps5lab.efi_vm import (e820_wire, efi_wire, flatview, allocation_owners,
    verify_topology, carve_high, vm_metadata_dry_run, verify_table_extension, table_leaves, covered)

OUT = ROOT / 'evidence/globe700-efi-vm'
OLD = ROOT / 'evidence/globe700-preload'


def main():
    assert sha256(KERNEL) == EXPECTED
    OUT.mkdir(parents=True, exist_ok=True)
    contract = inspect_elf64(KERNEL)
    profile = json.loads((OLD/'ram-report.json').read_text())
    mtree = (OLD/'ram-memory-tree.txt').read_text()
    plan, payload = prepare_preload(contract, KERNEL.read_bytes(), profile, mtree)
    historical = json.loads((OLD/'preload-plan.json').read_text())
    assert plan == historical, 'Current handoff differs from captured historical plan'
    assert profile['e820_sha256'] == sha256(OLD/'ram-e820.bin')
    owners, efi = allocation_owners(contract, plan, payload)
    result = verify_topology(e820_wire((OLD/'ram-e820.bin').read_bytes()), efi_wire(efi),
                             flatview(mtree), profile['memory_size_summary']['base-memory'], owners)
    result['sources'] = [dict(path=str(p.relative_to(ROOT)), sha256=sha256(p)) for p in
        (KERNEL, OLD/'ram-report.json', OLD/'ram-e820.bin', OLD/'ram-memory-tree.txt', OLD/'preload-plan.json')]
    result['handoff_bytes_unchanged'] = True
    result['preload_sha256'] = plan['preload_sha256']
    result['owners'] = owners
    result['external_rela_destinations_quarantined'] = sum(not r['target_in_declared_load_memory'] for r in contract['relocations'])
    # A concrete allocator prerequisite: test the top interval's exact boundary
    # and the next page, which must fall back to another interval or fail.
    # No claimed native vm_page structure size, no committed physical allocation.
    free = result['conservative_vm_free_ranges']
    last_start, last_end = free[-1]
    max_size = last_end-last_start
    requests = [0x4000, 0x100000, max_size, max_size+0x4000, 0x400000000]
    plans = []
    for size in requests:
        try:
            allocation = carve_high(free, size)
            plans.append(dict(request=size, feasible=True, allocation=allocation))
        except ValueError as e:
            plans.append(dict(request=size, feasible=False, reason=str(e)))
    result['independent_vm_reservation_preflight'] = dict(
        scope='Dry-run only; high-end native carve arithmetic, no guessed VM metadata ABI',
        largest_top_interval_bytes=max_size, requests=plans,
        platform_16g_request_rip=0xffffffff80bce39e,
        platform_16g_request_condition='80bce340 mode != 1 AND (80c87570 returns zero OR feature 0x6b set); size16GiB minus offset0/2GiB',
        platform_16g_request_feasible=False,
        unknown_native_metadata_size_global=0xffffffff841c2bf0,
        platform_queries_and_post_pmap_free_end_verified_by_execution=False)
    # The native dump map is unavailable until initialization. Use the same
    # conservative test map for both arrays, explicitly as a partial dry-run.
    result['known_vm_metadata_dry_run'] = vm_metadata_dry_run(free,free)
    build=ROOT/'build/globe-efi-vm';build.mkdir(parents=True,exist_ok=True)
    loader=build/'preload-loader.bin'
    argv=[tool('nasm',[]),'-Werror','-f','bin','-DLAB_NATIVE_GDT_COMPAT=1',
          f'-DSTACK_TOP={plan["stack_top"]}','-DLAB_ARGUMENT_PFNS=1',f'-DLAB_MODULE_PFN={plan["module_pfn"]}',
          f'-DLAB_END_PFN={plan["end_pfn"]}',str(ROOT/'guest/sony/globe-entry-probe.asm'),'-o',str(loader)]
    subprocess.run(argv,check=True,capture_output=True,timeout=30)
    assert sha256(loader)==json.loads((OLD/'preflight.json').read_text())['loader_sha256']
    tables,mapping=make_tables(plan['segment_mapping'],loader.stat().st_size)
    tables,mapping=add_low_mapping(tables,mapping)
    final,_=map_ranges(tables,mapping,plan['mappings'])
    assert len(final)<=0x40000
    result['page_tables']=verify_table_extension(tables,final,TABLES,plan['mappings'],
        (plan['quarantine_va_start'],plan['quarantine_va_end']))
    result['page_tables']['loader_sha256']=sha256(loader)
    leaves=table_leaves(final,TABLES)
    checked=0
    for s in contract['program_headers']:
        if s['type']!=1:continue
        pa=s['vaddr']-plan['words']['kernel_window_base']+plan['words']['physical_delta']
        for offset in range(0,s['memsz'],4096):
            assert leaves[s['vaddr']+offset]==dict(physical=pa+offset,
                writable=bool(s['flags']&2),executable=bool(s['flags']&1))
            checked+=1
    actual_e820=e820_wire((OLD/'ram-e820.bin').read_bytes())
    actual_flat=flatview(mtree)
    usable=[(r['start'],r['end']) for r in actual_e820 if r['type']==1]
    backing=[(r['start'],r['end']) for r in actual_flat if r['kind']=='ram' and r['name'].startswith('pc.ram')]
    for leaf in leaves.values():
        pa=leaf['physical']
        assert covered(pa,pa+4096,usable) and covered(pa,pa+4096,backing)
    result['page_tables'].update(pt_load_hardware_pages_checked=checked,
        all_mapped_pages_have_e820_and_writable_flatview_ram_backing=True)
    (OUT/'current-preload.bin').write_bytes(payload)
    (OUT/'efi-wire.bin').write_bytes(efi)
    write_json(OUT/'ownership.json', result)
    rows = ['| Interval fizic [start,end) | Stare | Proprietar | Surse |', '|---|---|---|---|']
    for r in result['normalized']:
        rows.append(f"| `0x{r['start']:X}..0x{r['end']:X}` | {r['state']} | {r['owner'] or '-'} | {', '.join(r['provenance']) or 'niciuna: gaura nemapata'} |")
    (OUT/'physical-intervals.md').write_text('\n'.join(rows)+'\n')
    rows = ['| Interval VM [start,end) | PFN16K | Pagini | Stare | Intervale fizice sursa |', '|---|---|---|---|---|']
    for r in result['vm_16k']:
        rows.append(f"| `0x{r['start']:X}..0x{r['end']:X}` | {r['first_pfn']} | {r['pages']} | {r['state']} | {r['physical_intervals']} |")
    (OUT/'vm-pages.md').write_text('\n'.join(rows)+'\n')
    print(json.dumps({k:result[k] for k in ('passed','conservative_vm_free_ranges','conservative_vm_free_bytes',
        'conservative_vm_free_pages','partial_vm_bytes_withheld','native_efi_insertion','external_rela_destinations_quarantined')}))


if __name__ == '__main__':
    main()
