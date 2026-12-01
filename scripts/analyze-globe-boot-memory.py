"""Offline reconstruction of RELA, kdata serialization and loader ownership."""
from collections import Counter,defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_preload import prepare_preload
from ps5lab.boot_ownership import ownership_map
from ps5lab.elf_relocations import relocation_plan,DeclaredRelocationImage
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-boot-prerequisites'
BUILD=ROOT/'build/globe-boot-prerequisites'
KDHASH='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
MASK=(1<<64)-1


def packed_json(path,value):
    path.write_bytes(gzip.compress((json.dumps(value,indent=2)+'\n').encode(),mtime=0))


def main():
    from elftools.elf.elffile import ELFFile
    OUT.mkdir(parents=True,exist_ok=True);BUILD.mkdir(parents=True,exist_ok=True)
    kdpath=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin'
    assert sha256(KERNEL)==EXPECTED and sha256(kdpath)==KDHASH
    c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();kd=kdpath.read_bytes()
    loads=[s for s in c['program_headers'] if s['type']==1];rs=c['relocations']
    with KERNEL.open('rb') as stream:
        other=list(ELFFile(stream).get_segment(5).get_relocation_tables()['RELA'].iter_relocations())
        assert [(r['r_offset'],r['r_info'],r['r_addend']) for r in other]==[(r['target'],8,r['addend']) for r in rs]
    profile=json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text())
    plan,payload=prepare_preload(c,data,profile,(ROOT/'evidence/globe700-preload/ram-memory-tree.txt').read_text())
    old=json.loads((ROOT/'evidence/globe700-preload/preload-plan.json').read_text())
    assert plan==old,'Structural guard must preserve the existing handoff exactly'
    write_json(OUT/'ownership-map.json',ownership_map(c,plan))
    occupied=[dict(start=r['va'],end=r['va']+r['size'],role=r['role']) for r in plan['mappings']]
    reloc=relocation_plan(c,data,occupied=occupied)
    assert (reloc['total'],reloc['covered'],reloc['unresolved'],reloc['changes_bytes'])==(67212,52242,14970,2952)
    packed_json(OUT/'relocations.json.gz',reloc)
    try:DeclaredRelocationImage(c,data)
    except ValueError as e:strict_refusal=str(e)
    else:raise AssertionError('Incomplete image was accepted as complete')
    image=DeclaredRelocationImage(c,data,scope='declared-only-analysis',occupied=occupied)
    staged=[]
    for s in loads:
        raw=image.images[s['index']];path=BUILD/f'declared-relocated-{s["index"]}.bin';path.write_bytes(raw)
        # Independent source records verify every covered serialized write.
        covered=[r for r in other if s['vaddr']<=r['r_offset'] and r['r_offset']+8<=s['vaddr']+s['memsz']]
        for r in covered:assert struct.unpack_from('<Q',raw,r['r_offset']-s['vaddr'])[0]==r['r_addend']&MASK
        # No bytes outside audited relocation fields may differ. Original
        # executable segment must remain entirely identical.
        original=data[s['offset']:s['offset']+s['filesz']]+bytes(s['memsz']-s['filesz'])
        last=0;changed_bytes=0
        for r in sorted(covered,key=lambda r:r['r_offset']):
            at=r['r_offset']-s['vaddr'];assert raw[last:at]==original[last:at]
            changed_bytes+=sum(a!=b for a,b in zip(raw[at:at+8],original[at:at+8]));last=at+8
        assert raw[last:]==original[last:]
        if s['flags']&1:assert raw==original
        staged.append(dict(index=s['index'],path=str(path),link_start=s['vaddr'],declared_bytes=s['memsz'],
            sha256=sha256(path),covered_writes=len(covered),changed_bytes=changed_bytes,
            independent_pyelftools_readback=True,bytes_outside_relocation_fields_unchanged=True))
    # A nonzero bias is checked independently for every covered destination;
    # it is an arithmetic sensitivity test, not an alternative Sony placement.
    shifted=DeclaredRelocationImage(c,data,bias=0x200000,scope='declared-only-analysis')
    for r in other:
        if any(s['vaddr']<=r['r_offset'] and r['r_offset']+8<=s['vaddr']+s['memsz'] for s in loads):
            assert struct.unpack('<Q',shifted.read(r['r_offset']+0x200000,8))[0]==(r['r_addend']+0x200000)&MASK
    del shifted
    external=external_directory(c,data,kd)
    write_json(OUT/'external-relocation-structures.json',external)
    correspondence=kdata_correspondence(c,data,kd)
    packed_json(OUT/'kdata-page-correspondence.json.gz',correspondence)
    write_json(OUT/'kdata-summary.json',{k:v for k,v in correspondence.items() if k!='anchors'})
    write_json(OUT/'relocation-validation.json',dict(kernel_sha256=EXPECTED,kdata_sha256=KDHASH,
        total=67212,file_backed_destinations=52242,zero_fill_destinations=0,external_destinations=14970,
        original_fields_already_equal_addend=49290,original_zero_fields_requiring_relocation=2952,
        source_parsers_agree_on_every_record=True,strict_complete_image_refused=strict_refusal,
        staged_segments=staged,nonzero_bias_all_covered_writes_verified=0x200000,
        instruction_bytes_changed=False,source_headers_changed=False,external_allocations_proven=0,
        external_destinations_initialized=0,loader_plan_and_preload_payload_unchanged=True,
        preload_sha256=hashlib.sha256(payload).hexdigest(),new_sony_execution=False,complete_boot_image=False))
    assert sha256(KERNEL)==EXPECTED and sha256(kdpath)==KDHASH
    print(json.dumps(dict(covered_writes=52242,changed_fields=2952,external_records=external['record_count'],
        unknown_external_targets=14970,staged_image_complete=False,kdata_anchors=len(correspondence['anchors']))))


def external_directory(c,data,kd):
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    md=Cs(CS_ARCH_X86,CS_MODE_64);code_operations=Counter();direct_calls=Counter()
    loads=[s for s in c['program_headers'] if s['type']==1]
    bad=[r for r in c['relocations'] if not r['target_in_declared_load_memory']]
    base=bad[0]['target'];groups=defaultdict(dict)
    for r in bad:groups[(r['target']-base)//32][(r['target']-base)%32]=r['addend']&MASK
    assert len(groups)==5092 and set(groups)==set(range(5092))
    assert Counter(tuple(g) for g in groups.values())=={(0,8,16):4786,(8,16):306}
    entries=[]
    for n,g in groups.items():
        address=base+n*32
        fmt=g[8];offset=file_offset(loads,fmt,1);text=data[offset:offset+256].split(b'\0')[0].decode('utf-8',errors='replace')
        if 0 in g:
            segment=next(s for s in loads if s['vaddr']<=g[0]<s['vaddr']+s['filesz']);assert segment['flags']&1
            code_offset=file_offset(loads,g[0],15)
            instruction=next(md.disasm(data[code_offset:code_offset+15],g[0],count=1))
            code_operations[instruction.mnemonic]+=1
            if instruction.mnemonic=='call':direct_calls[instruction.op_str]+=1
            original_code=dict(rip=g[0],bytes_hex=instruction.bytes.hex(),mnemonic=instruction.mnemonic,operands=instruction.op_str)
        else:original_code=None
        entries.append(dict(ordinal=n,address=address,code_site=g.get(0),format_pointer=fmt,
            format_excerpt=text,storage_pointer=g[16],missing_relocated_code_field=0 not in g,
            original_code=original_code,
            unrelocated_scalar_at_24='unknown; not supplied by RELA',ownership='unknown',
            structure='32-byte record inferred from complete stride/slot pattern',executed=False))
    # Look for real adjacent format/storage pointer pairs. This avoids counting
    # the addend fields in the source RELA table as recovered target objects.
    slides=(0,0x13c60000);wanted={}
    for e in entries:
        for slide in slides:wanted[((e['format_pointer']+slide)&MASK,(e['storage_pointer']+slide)&MASK)]=(e['ordinal'],slide)
    hits=[];words=memoryview(kd).cast('Q')
    assert sys.byteorder=='little'
    for n,pair in enumerate(zip(words,words[1:])):
        if pair in wanted:
            ordinal,slide=wanted[pair];hits.append(dict(kdata_offset=n*8,record_ordinal=ordinal,assumed_pointer_bias=slide))
    table_end=base+len(groups)*32
    write_json(OUT/'external-records.json',dict(start=base,end=table_end,entries=entries))
    # Raw addends are present in kdata's original RELA table. They must not be
    # mislabeled as the missing initialized diagnostic objects.
    rela_va=next(x['value'] for x in c['dynamic'] if x['tag']==7)
    size=next(x['value'] for x in c['dynamic'] if x['tag']==8)
    ro=next(s for s in loads if s['flags']==4)
    off=file_offset(loads,rela_va,size);kd_off=rela_va-ro['vaddr']
    assert data[off:off+size]==kd[kd_off:kd_off+size]
    return dict(start=base,write_end=max(r['target']+8 for r in bad),inferred_directory_end=table_end,
        record_count=5092,record_stride=32,three_pointer_records=4786,two_pointer_records=306,
        relocation_fields=14970,storage_pointer_min=min(e['storage_pointer'] for e in entries),
        storage_pointer_max=max(e['storage_pointer'] for e in entries),
        code_site_operations=dict(code_operations),direct_call_targets=dict(direct_calls),
        adjacent_format_storage_pairs_in_kdata=hits,
        complete_original_rela_table_equal_in_kdata=True,kdata_rela_offset=kd_off,rela_bytes=size,
        legitimate_loader_owned_allocations_established=0,nonpointer_fields_recovered=False,
        interpretation='Diagnostic-site directory and pointed storage are strongly suggested by slot classes and original log/panic call sites; exact ABI, scalar fields, ownership and lifetime remain unknown',
        adjacent_pair_search_scope='8-byte-aligned offsets, pointer biases 0 and 13C60000 only',
        original_pt_load_sizes_preserved=True,new_mapping_or_population_performed=False)


def kdata_correspondence(c,data,kd):
    loads=[s for s in c['program_headers'] if s['type']==1];ro=next(s for s in loads if s['flags']==4)
    index=defaultdict(list)
    for at in range(0,len(kd)-4095,4096):
        page=kd[at:at+4096]
        if any(page):index[hashlib.sha256(page).digest()].append(at)
    anchors=[];counts=Counter()
    for s in loads:
        for delta in range(0,s['filesz']-4095,4096):
            page=data[s['offset']+delta:s['offset']+delta+4096]
            hits=index.get(hashlib.sha256(page).digest(),[]) if any(page) else []
            if len(hits)==1:
                at=hits[0];assert page==kd[at:at+4096] # independent full byte comparison
                adjustment=at-(s['vaddr']+delta-ro['vaddr'])
                anchors.append(dict(segment=s['index'],link_va=s['vaddr']+delta,kdata_offset=at,adjustment=adjustment,
                    page_sha256=hashlib.sha256(page).hexdigest(),full_page_bytes_equal=True))
                counts[f"{s['index']}:{adjustment}"]+=1
    ro_anchors=[a for a in anchors if a['segment']==ro['index']]
    transitions=[]
    for n,a in enumerate(ro_anchors):
        if n and a['adjustment']!=ro_anchors[n-1]['adjustment']:
            transitions.append(dict(previous=ro_anchors[n-1],next=a))
    assert len(transitions)==1 and transitions[0]['previous']['adjustment']==0 and transitions[0]['next']['adjustment']==-4096
    previous,next_=transitions[0]['previous'],transitions[0]['next']
    unresolved_page=previous['link_va']+4096
    assert next_['link_va']==unresolved_page+4096
    pointer_counts=Counter();external_counts=Counter()
    for r in c['relocations']:
        at=r['target']-ro['vaddr']+(-4096 if r['target']>=next_['link_va'] else 0)
        if not 0<=at<=len(kd)-8:continue
        observed=struct.unpack_from('<Q',kd,at)[0];expected=((r['addend']&MASK)+0x13c60000)&MASK
        key='matches_bias' if observed==expected else 'zero' if observed==0 else 'minus_one' if observed==MASK else 'other'
        (pointer_counts if r['target_in_declared_load_memory'] else external_counts)[key]+=1
    missing=file_offset(loads,unresolved_page,4096);page=data[missing:missing+4096]
    return dict(kernel_sha256=EXPECTED,kdata_sha256=KDHASH,search_bytes=len(kd),
        unique_nonzero_page_anchors=len(anchors),anchor_counts=dict(counts),anchors=anchors,
        ro_transition=transitions,unmatched_transition_page=dict(link_va=unresolved_page,
            sha256=hashlib.sha256(page).hexdigest(),nonzero_bytes=sum(bool(b) for b in page),
            identical_aligned_kdata_page_offsets=index.get(hashlib.sha256(page).digest(),[])),
        pointer_value_bias=0x13c60000,covered_pointer_comparisons=dict(pointer_counts),
        external_pointer_comparisons=dict(external_counts),
        byte_offset_mapping_and_pointer_bias_are_distinct=True,
        bias_authenticates_capture_base=False,complete_coherent_checkpoint=False,
        relocation_ownership_resolved_from_kdata=False,kdata_bytes_used_to_initialize_guest=False)


if __name__=='__main__':main()
