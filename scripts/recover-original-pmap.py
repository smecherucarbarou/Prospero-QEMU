"""Recover a bounded original runtime paging view from existing kdata.

Projection is checked against every existing byte anchor and original preload
coordinates. Never treats runtime pages as a cold-boot handoff or replays them.
"""
import gzip
import hashlib
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.capture_projection import CaptureProjection
from ps5lab.early_paging import walk,CaptureMissing
from ps5lab.preload_metadata import parse_preload

OUT=ROOT/'evidence/globe700-boot-contract'
RO=0xffffffff80e70000
WINDOW=0xffffffff80000000
MASK=(1<<64)-1


def main():
    data=KERNEL.read_bytes();kd=(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin').read_bytes()
    assert hashlib.sha256(data).hexdigest()==EXPECTED
    assert hashlib.sha256(kd).hexdigest()=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    c=inspect_elf64(KERNEL);loads=[x for x in c['program_headers'] if x['type']==1]
    anchors=json.loads(gzip.decompress((ROOT/'evidence/globe700-boot-prerequisites/kdata-page-correspondence.json.gz').read_bytes()))['anchors']
    for a in anchors:
        off=file_offset(loads,a['link_va'],4096)
        assert data[off:off+4096]==kd[a['kdata_offset']:a['kdata_offset']+4096]
        assert hashlib.sha256(data[off:off+4096]).hexdigest()==a['page_sha256']
    assert len(anchors)==4178
    previous=json.loads((ROOT/'evidence/globe700-handoff/recovered-preload.json').read_text())
    records,length=parse_preload(kd,previous['offset']);tags={r['tag']:r['payload'] for r in records}
    assert length==previous['bytes']
    q=lambda tag:struct.unpack('<Q',tags[tag])[0]
    span=max(s['vaddr']+s['memsz'] for s in loads)-min(s['vaddr'] for s in loads)
    bias=q(3)-min(s['vaddr'] for s in loads);assert bias==0x13c60000 and q(4)==span
    def candidate_global(va,n=8):
        offset=va-RO-4096
        return int.from_bytes(kd[offset:offset+n],'little'),offset
    window_word,_=candidate_global(0xffffffff8446d238)
    placement,_=candidate_global(0xffffffff8446d240)
    delta,_=candidate_global(0xffffffff8446d248)
    assert window_word==0 and placement==bias and delta==0
    # This is a candidate physical coordinate model, supported by independently
    # recovered environment/module/free pointers and later native table bytes.
    origin=RO+bias-WINDOW+delta
    transition=next(a for a in anchors if a['adjustment']==-4096)
    cut=transition['kdata_offset'];gap=4096
    assert transition['link_va']-RO==cut+gap
    regions=[dict(physical=origin,offset=0,size=cut,evidence='4178 exact ELF/kdata anchors; pre-discontinuity'),
        dict(physical=origin+cut+gap,offset=cut,size=len(kd)-cut,evidence='post-discontinuity anchors plus original preload and native pmap structure checks')]
    projection=CaptureProjection(kd,regions)
    image_pa=q(3)-WINDOW+delta
    assert image_pa==0x13e70000
    page_end=(image_pa+q(4)+4095)&~4095
    assert q(0x8006)==page_end==0x1833a000
    assert q(0x8008)==page_end+8192==0x1833c000
    assert projection.offset(page_end+4096,length)==previous['offset']
    root,root_offset=candidate_global(0xffffffff844177b0)
    native_instructions=[]
    for va,expected in ((0xffffffff80aa395d,'4889054c3e9703'),
                        (0xffffffff80aa44a5,'488b1504339703'),
                        (0xffffffff80aa44ac,'0f22da')):
        offset=file_offset(loads,va,len(bytes.fromhex(expected)))
        assert data[offset:offset+len(bytes.fromhex(expected))].hex()==expected
        native_instructions.append(dict(rip=va,file_offset=offset,bytes_hex=expected))
    pml4,_=candidate_global(0xffffffff84418be4,4);pdpt,_=candidate_global(0xffffffff84418be8,4)
    recursive,_=candidate_global(0xffffffff8441779c,4)
    dmap=0xffff800000000000|(pml4<<39)|(pdpt<<30)
    assert (root,pml4,pdpt,recursive)==(0x18351000,467,56,258)
    state=dict(cr0=0x80010033,cr3=root,cr4=0x20,efer=0xd00)
    root_bytes=projection.read(root,4096)
    present=[dict(index=n,entry=v[0],table_physical=v[0]&0x000ffffffffff000,nx=bool(v[0]>>63))
        for n,v in enumerate(struct.iter_unpack('<Q',root_bytes)) if v[0]&1]
    assert [e['index'] for e in present]==[258,467,511]
    assert next(e for e in present if e['index']==recursive)['table_physical']==root
    # Independent simple 4-level walk using only physical entry masks; no
    # imported walker, no hidden missing-page padding. Compare its PA output.
    def other(va,cr3=root):
        table=cr3
        for shift in (39,30,21,12):
            entry,=struct.unpack('<Q',projection.read(table+((va>>shift)&511)*8,8))
            if not entry&1:return None
            if shift==12 or shift in (21,30) and entry&128:
                return (entry&0x000ffffffffff000&~((1<<shift)-1))+(va&((1<<shift)-1))
            table=entry&0x000ffffffffff000
        raise AssertionError('Unfinished independent walk')
    translations=[]
    for label,va,expected in [
        ('runtime_kernel_base',q(3),image_pa),
        ('runtime_kernel_entry',(c['entry']+bias)&MASK,c['entry']+bias-WINDOW),
        ('runtime_kdata_start',RO+bias,origin),
        ('runtime_root_self_alias',dmap+root,root),
        ('runtime_mpbs_first_read',dmap+0x9b6c4,0x9b6c4),
        ('runtime_mpbs_second_page',dmap+0x9c154,0x9c154),
        ('early_literal_alias',0xffff80000009b6c4,None)]:
        result=walk(projection.read,va,state,52)
        assert result['physical_address']==expected==other(va)
        if expected is not None:assert walk(projection.read,va,state,40)['physical_address']==expected
        translations.append(dict(label=label,walk=result))
    for a in anchors:
        virtual=a['link_va']+bias;expected=virtual-WINDOW+delta
        result=walk(projection.read,virtual,state,52)
        assert result['access_allowed'] and result['physical_address']==expected==other(virtual)
        assert projection.offset(expected,4096)==a['kdata_offset']
    missing_low=[]
    for pa,size in ((0x9b000,4096),(0x9c000,4096)):
        try:projection.read(pa,size)
        except CaptureMissing as error:missing_low.append(dict(physical=pa,bytes=size,reason=str(error)))
        else:raise AssertionError('Original low memory was unexpectedly present')
    # Only root-like captured pages sharing the verified relocated kernel map;
    # this is candidate discovery, not a claim about original task identities.
    candidates=[]
    for offset in range(cut,len(kd)-4095,4096):
        entry,=struct.unpack_from('<Q',kd,offset+511*8);pa=entry&0x000ffffffffff000
        if not entry&1 or entry&128 or not origin<=pa<origin+len(kd)+4096:continue
        entries=[x[0] for x in struct.iter_unpack('<Q',kd[offset:offset+4096]) if x[0]&1]
        if not 1<=len(entries)<=64 or any(x&128 or (x&0x000ffffffffff000)>=(1<<40) for x in entries):continue
        candidate=origin+offset+gap
        try:kernel=other(c['entry']+bias,candidate)
        except CaptureMissing:continue
        if kernel!=c['entry']+bias-WINDOW:continue
        early=other(0xffff80000009b6c4,candidate)
        candidates.append(dict(root_physical=candidate,kdata_offset=offset,present_entries=len(entries),early_literal_translation=early,
                               original_cr3_checkpoint=False))
    assert len(candidates)==27 and all(x['early_literal_translation'] is None for x in candidates)
    cached_fields=[]
    fields=json.loads((ROOT/'evidence/globe700-mpbs/mpbs-fields.json').read_text())
    for field in fields['values']+fields['missing']:
        destination=field.get('destination')
        if destination is None:continue
        value,offset=candidate_global(destination,field['size'])
        cached_fields.append(dict(mpbs_offset=field['offset'],cache_link_va=destination,
            kdata_offset=offset,size=field['size'],runtime_bytes_hex=kd[offset:offset+field['size']].hex(),
            original_initial_value_proven=False,classification='original_artifact',
            lifetime='Captured cache only; native copy/setter lifetime is not an original MPBS checkpoint'))
    pointer_patterns=[]
    for label,value in [('early_literal_base',0xffff80000009b000),
                        ('runtime_mpbs_base',dmap+0x9b000),
                        ('runtime_first_field',dmap+0x9b6c4)]:
        pattern=struct.pack('<Q',value);offsets=[];at=0
        while True:
            at=kd.find(pattern,at)
            if at<0:break
            offsets.append(at);at+=1
        pointer_patterns.append(dict(label=label,value=value,kdata_offsets=offsets,
            implication='Literal qword occurrences only; not pointer provenance or absence of constructed references'))
    efi=previous['efi']['entries']
    low_owner=[d for d in efi if d['physical']<=0x9b000 and 0x9c15c<=d['end']]
    report=dict(schema='original-runtime-pmap-recovery-v1',classification='original_artifact plus explicit coordinate inference',
        kernel_sha256=EXPECTED,kdata_sha256=hashlib.sha256(kd).hexdigest(),
        projection=dict(regions=regions,missing_physical_interval=[origin+cut,origin+cut+gap],
            runtime_bias=bias,physical_delta_candidate=delta,validated_elf_kdata_anchors=len(anchors),
            kernel_physical_candidate=image_pa,environment_physical=page_end,module_physical=page_end+4096,
            original_preload_offset=previous['offset'],free_end_physical=q(0x8008),
            extrapolation_beyond_file_anchors_corroborated_by_page_tables=True,
            capture_acquisition_provenance_authenticated=False),
        root_candidate=dict(physical=root,global_link_va=0xffffffff844177b0,global_kdata_offset=root_offset,
            root_kdata_offset=projection.offset(root,4096),present_entries=present,
            original_writer_rip=0xffffffff80aa395d,original_cr3_consumer_rip=0xffffffff80aa44ac,
            cpu_cr3_captured=False,phase='post_pmap'),
        original_root_instruction_bytes=native_instructions,
        direct_map=dict(pml4=pml4,pdpt=pdpt,base=dmap,recursive_index=recursive,
            source_global_addresses=[0xffffffff84418be4,0xffffffff84418be8],phase='post_pmap'),
        translations=translations,independent_walks_agree=True,original_anchor_translation_checks=4178,
        mpbs_runtime_cache_candidates=cached_fields,mpbs_literal_pointer_search=pointer_patterns,
        root_candidates=candidates,missing_original_low_memory=missing_low,
        original_efi_low_reservation=low_owner,
        mpbs_initial_contents_recovered=False,mpbs_original_producer_found=False,
        early_root_recovered=False,original_early_mapping_not_reconstructed=True,
        reason_runtime_replay_rejected='Recovered root lacks PML4[256]; it uses late indices 467/56. Early BSS-zero consumers would still address the unmapped literal. Also low physical contents were never captured.',
        initial_control_register_values_not_authenticated=True,
        original_pat_mtrr_cache_attributes_and_tlb_not_captured=True,
        walker_context_is_hypothesis=dict(**state,physical_bits=52,
            note='Long-mode 4-level/NXE context for decoding captured tables; exact original CR0/CR4/EFER/CPUID and TLB not captured. Relevant walks also agree at MAXPHYADDR=40.'),
        kdata_used_as_guest_state=False,new_sony_execution=False)
    write_json(OUT/'original-pmap.json',report)
    print(json.dumps(dict(runtime_root=hex(root),dmap=hex(dmap),anchors_checked=4178,
        candidate_roots=len(candidates),runtime_mpbs_physical=hex(0x9b6c4),low_contents_recovered=False,
        early_literal_present=False,original_cold_boot_contract_recovered=False)))


if __name__=='__main__':main()
