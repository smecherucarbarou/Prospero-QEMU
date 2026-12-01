"""Validate the historical Sony capture with an independent physical walker.

Read-only: no builder imports, QEMU launches, mappings or MPBS values injected.
An optional offline sensitivity copy is clearly separated from captured state.
"""
import gzip
import hashlib
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.early_paging import PhysicalCapture,walk,walk_range,inventory,audit_allocations,vm_interior,parse_mpbs
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-mpbs'
CAPTURE=ROOT/'evidence/globe700-sony-msr/execution'
VA=0xffff80000009b6c4


def load(path):
    return json.loads(path.read_bytes() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes()))


def main():
    r=load(CAPTURE/'report.json');proof=load(CAPTURE.parent/'independent-execution.json')
    state=r['final_registers'];plan=r['handoff']['plan'];run=Path(r['run_dir'])
    assert proof['experimental_total_retired']==r['verified_instruction_count']==17280
    assert proof['original_rx_snapshots_unchanged'] and proof['all_rsp_register_pairs_match']
    profile=load(CAPTURE.parent/'profiles/cpuid-hypervisor-profile.json')
    width=next(x['eax']&255 for x in profile['rows'] if x['leaf']==0x80000008 and x['subleaf']==0)
    assert width==40
    before=(run/'tables.bin').read_bytes();observed=(CAPTURE/'observed-tables.bin').read_bytes()
    assert len(before)==len(observed) and len(observed)%4096==0
    memory=PhysicalCapture([(0x200000,observed)])
    census=inventory(memory.read,state,width)
    expected={}
    def expect(va,pa,size,writable,executable,role):
        for offset in range(0,(size+4095)//4096*4096,4096):
            if va+offset in expected:raise ValueError('Overlapping expected allocation')
            expected[va+offset]=dict(pa=pa+offset,writable=writable,executable=executable,role=role)
    expect(0,0,4096,True,False,'BDA observation page; no general ownership of all bytes')
    expect(0x70000,0x70000,4096,True,False,'Original lab stack page')
    expect(0x9b000,0x9b000,4096,True,False,'Three laboratory scalars only; unknown remaining firmware fields')
    expect(0x100000,0x100000,(run/'loader.bin').stat().st_size,False,True,'Own mode-transition loader')
    for s in plan['segment_mapping']['segments']:
        expect(s['link_vaddr'],s['staging_physical'],s['memory_bytes'],'W' in s['permissions'],'X' in s['permissions'],f"PT_LOAD {s['index']}")
    for allocation in plan['mappings']:
        expect(allocation['va'],allocation['pa'],allocation['size'],True,False,allocation['role'])
    ram=load(CAPTURE.parent/'profiles/ram-report.json')
    usable=[(x['base'],x['end']) for x in ram['e820'] if x['type']==1]
    ownership=audit_allocations(census['leaves'],expected,usable,
        [(plan['quarantine_pa_start'],plan['quarantine_pa_end']),(0x1ffe0000,0x20000000)])
    assert not any(leaf['pa']<0x240000 and leaf['pa']+leaf['size']>0x200000 for leaf in census['leaves'])
    # Check physical A/D updates separately from software-created mappings.
    changes=[]
    for offset in range(0,len(before),8):
        a,=struct.unpack_from('<Q',before,offset);b,=struct.unpack_from('<Q',observed,offset)
        if a==b:continue
        assert a&1 and b&1 and a&~0x60==b&~0x60 and a&0x60 & ~(b&0x60)==0
        changes.append(dict(entry_physical=0x200000+offset,before=a,after=b))
    control_changes=[]
    for n,step in enumerate(r['steps']):
        for register in ('cr0','cr3','cr4','efer'):
            if step['before'][register]!=step['after'][register]:
                control_changes.append(dict(event=n,rip=step['rip'],register=register,before=step['before'][register],after=step['after'][register]))
    assert not any(x['register']=='cr3' for x in control_changes)
    forbidden_guest_table_writes=[]
    physical_pages={leaf['va']:leaf['pa'] for leaf in census['leaves']}
    for n,step in enumerate(r['steps']):
        for write in step['writes_after']:
            address=write['address'];length=len(bytes.fromhex(write['bytes_hex']))
            for chunk in range(address//4096*4096,(address+length+4095)//4096*4096,4096):
                pa=physical_pages.get(chunk)
                if pa is not None and 0x200000<=pa<0x240000:forbidden_guest_table_writes.append(dict(event=n,rip=step['rip'],write=write))
    assert not forbidden_guest_table_writes
    target=walk_range(memory.read,VA,8,state,width)
    assert not target['allowed'] and target['parts'][0]['walk']['status']=='not_present'
    missing=target['parts'][0]['walk']['missing_entry']
    assert (missing['entry_physical'],missing['index'],missing['entry'])==(0x200800,256,0)
    controls=dict(cr0=state['cr0'],cr3=state['cr3'],cr4=state['cr4'],efer=state['efer'],
        cr2=state['cr2'],cpl=state['cs']&3,pcid_enabled=bool(state['cr4']&(1<<17)),
        pge_enabled=bool(state['cr4']&(1<<7)),la57_enabled=bool(state['cr4']&(1<<12)),
        nxe_enabled=bool(state['efer']&(1<<11)))
    low=load(CAPTURE/'report.json')['low_page_final'];assert sha256(Path(low['path']))==low['sha256']
    raw=Path(low['path']).read_bytes()
    fields=[]
    # Exact read sizes, RIPs and destination globals from original instructions.
    defs=[(0x6c4,8,0x808c483f,0x841bee70),(0x6cc,4,0x808c4856,0x841bee78),
        (0x6dc,1,0x808c486b,0x841beeb8),(0x6e0,4,0x808c4881,0x841bee84),
        (0x6dd,1,0x808c4896,0x841bee7c),(0xf48,4,0x808c48ac,0x841bee80),
        (0xf6c,4,0x808c48c1,0x841beebc),(0xf70,4,0x808c48d6,0x841beec0),
        (0xf74,4,0x808c48eb,0x841beec4),(0xf78,4,0x808c4900,0x841beec8),
        (0x6be,1,0x808c4915,0x841beeb0),(0x6c0,4,0x808c492b,0x841beeb4),
        (0x310,6,0x808c4933,0x841beecc),(0x318,6,0x808c4951,0x841beed2),
        (0x350,64,0x808c496f,0x841bee20),(0x6d4,4,0x808c498d,0x841beed8),
        (0x6d8,4,0x808c49ab,0x841beedc),(0xf44,3,0x808c49c9,0x841beee0),
        (0xf5c,1,0x808c4a5b,0x841bee98),(0x6e4,8,0x808c4a68,0x841beea0),
        (0x6ec,8,0x808c4a76,0x841beea8),(4,4,0x808c4ab9,None),(0x1154,8,0x808c4ace,0x841bee90),
        (0x744,0x800,0x808c44de,None)]
    for offset,size,rip,destination in defs:
        fields.append(dict(offset=offset,size=size,consumer_rip=0xffffffff00000000|rip,
                           destination=(0xffffffff00000000|destination) if destination else None))
    block=parse_mpbs(raw,fields)
    block.update(provenance='Captured laboratory scalar page, not an authentic MPBS image',
        minimum_extent_including_opaque_copy=0x115c,
        opaque_copy=dict(offset=0x744,size=0x800,entry=0xffffffff808c44b0,tailcall=0xffffffff808c44de,destination='caller RDI'),
        original_length_version_checksum_unknown=True,
        old_scalars=[dict(offset=x,size=8) for x in (0xf4c,0xf54,0x6f4)])
    # Offline, deliberately naive alias-copy hypothesis: it translates the
    # address but still fails MPBS syntax and creates extra unowned aliases.
    mutated=bytearray(observed)
    struct.pack_into('<Q',mutated,256*8,struct.unpack_from('<Q',observed,0)[0])
    hypothetical=PhysicalCapture([(0x200000,mutated)])
    synthetic=walk(hypothetical.read,VA,state,width)
    assert synthetic['physical_address']==0x9b6c4 and not block['signature_matches']
    try:
        audit_allocations(inventory(hypothetical.read,state,width)['leaves'],expected,usable,[])
    except ValueError as error:ownership_rejection=str(error)
    else:raise AssertionError('Unexpected high aliases were accepted')
    free=load(ROOT/'evidence/globe700-rea/efi-ownership/ownership.json')['conservative_vm_free_ranges']
    vm_pages=sum((end-start)//16384 for start,end in free)
    assert vm_pages==28243 and all(vm_interior(a,b)==(a,b) for a,b in free)
    write_json(OUT/'mpbs-fields.json',block)
    report=dict(schema='globe700-independent-early-paging-v1',capture_validation_passed=True,
        frontier_dependency_resolved=False,frontier_instruction_retired=False,sony_guest_launched=False,
        page_fault_observed_at_frontier=False,walk_exception_is_prediction=True,
        virtual_address=VA,register_state=controls,measured_maxphyaddr_bits=width,
        actual_walk=target,missing_entry=missing,ownership=ownership,
        table_pages=census['table_pages'],entries_examined=census['entries_examined'],
        table_bytes_captured=len(observed),hardware_ad_updates=changes,
        mapping_bits_changed_by_original_sony=False,observed_control_changes=control_changes,
        guest_table_writes=forbidden_guest_table_writes,tlb=dict(cache_contents_captured=False,
            claim='Captured stage-1 walk only; Sony stopped before access. No guest CR3 change or software PTE mutation observed.'),
        eligible_vm_16k_pages=vm_pages,
        expected_mapping_owner='Initial laboratory page tables are generated by the synthetic handoff; the missing original MPBS alias requires a pre-entry contract, not the later native pmap call.',
        original_hardware_owner_established=False,
        candidate_producers=[0xffffffff80aa3480],producer_callsite=0xffffffff80bca010,
        consuming_callsite=0xffffffff80bc9fde,producer_executed=False,
        minimum_boot_block_span=dict(bytes=0x115c,hardware_pages=2,
            literal_low_interval=[0x9b000,0x9c15c],physical_ownership_authenticated=False,
            second_low_identity_walk=walk(memory.read,0x9c154,state,width)),
        offline_sensitivity=dict(execution_evidence=False,sony_instructions_executed=0,
            mutation='copy low PML4 entry into index 256, only in an in-memory bytearray',
            hypothetical_walk=synthetic,mpbs_signature_valid=False,
            ownership_validation_rejection=ownership_rejection,actual_guest_tables_unchanged=True),
        confidence=dict(page_walk='captured physical entry and registers; independently implemented',
            field_layout='raw original instruction offsets/sizes; no authoritative type names',
            original_loader_mapping='required pre-entry state inferred from observed ordering; actual hardware ownership unknown'),
        remaining_unknowns=['Original MPBS contents and pre-entry producer','Original physical backing and high alias permissions',
            'Full MPBS length/version and semantic field definitions','Actual Sony TLB state; access was not attempted'],
        baseline_counts=dict(strict=15842,experimental=17280),
        source_hashes={str(p.relative_to(ROOT)):sha256(p) for p in
            (CAPTURE/'report.json',CAPTURE/'observed-tables.bin',run/'tables.bin',Path(low['path']))})
    write_json(OUT/'paging-validation.json',report)
    print(json.dumps(dict(capture_validated=True,frontier_resolved=False,indices=[x['index'] for x in target['parts'][0]['walk']['indices']],
        missing_entry_physical=hex(missing['entry_physical']),physical_translation=None,
        mapped_pages=ownership['mapped_4k_pages'],vm_pages=vm_pages,ad_updates=len(changes),
        naive_alias_rejected=ownership_rejection)))


if __name__=='__main__':main()
