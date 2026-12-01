"""Read-only Globe layout/entry analysis. Never launches QEMU.

Optional analysis packages are pinned in globe-analysis-requirements.txt.
Keep binary windows and third-party source in ignored build/research paths.
"""
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64, file_offset
from ps5lab.globe_entry_probe import KERNEL, EXPECTED, ENTRY
from ps5lab.globe_layout import relocation_geometry, pointer_correspondence, prefix_plan, MASK
from ps5lab.harness import ROOT, sha256, write_json, tool


OUT = ROOT/'evidence/globe700-layout'
KDATA_HASH = '9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
INIT = 0xffffffff80bc9030
STOP = 0xffffffff80bc908e


def main():
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64, __version__ as capstone_version
    from elftools.elf.elffile import ELFFile
    from elftools import __version__ as elftools_version
    OUT.mkdir(parents=True, exist_ok=True)
    build=ROOT/'build/globe-layout';build.mkdir(parents=True,exist_ok=True)
    kdpath=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin'
    before=[dict(path=str(p),sha256=sha256(p),mtime_ns=p.stat().st_mtime_ns) for p in (KERNEL,kdpath)]
    if before[0]['sha256']!=EXPECTED or before[1]['sha256']!=KDATA_HASH:
        raise ValueError('Original input identity differs')
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1]
    data=KERNEL.read_bytes();kd=kdpath.read_bytes();rs=c['relocations']
    # Independent implementation parses the complete dynamic relocation table.
    with KERNEL.open('rb') as stream:
        elf=ELFFile(stream)
        other=list(elf.get_segment(5).get_relocation_tables()['RELA'].iter_relocations())
        triples=[(r['r_offset'],r['r_info'],r['r_addend']) for r in other]
        assert triples==[(r['target'],r['type']|(r['symbol']<<32),r['addend']) for r in rs]
        assert all(dict(elf.get_segment(s['index']).header)['p_memsz']==s['memsz'] for s in loads)
    geom=relocation_geometry(c)
    md=Cs(CS_ARCH_X86,CS_MODE_64)
    def decode(va,size):
        off=file_offset(loads,va,size)
        rows=[dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str)
              for i in md.disasm(data[off:off+size],va)]
        if sum(len(bytes.fromhex(i['bytes_hex'])) for i in rows)!=size:
            raise ValueError('Incomplete decoding')
        return rows
    entry=decode(ENTRY,0x24);init=decode(INIT,STOP-INIT)
    assert len(entry)==9 and len(init)==19
    assert entry[-1]['mnemonic']=='call' and int(entry[-1]['operands'],16)==INIT
    boundary=decode(STOP,8)
    assert boundary[0]['bytes_hex']=='488b04254cbf0900'
    getter=decode(0xffffffff80bccc10,13)
    raw=bytes.fromhex(getter[2]['bytes_hex'])
    getter_target=getter[2]['rip']+len(raw)+struct.unpack_from('<i',raw,3)[0]
    assert getter_target==geom['declared_end']
    windows={
        'entry':(ENTRY,0x30),'init-prefix':(INIT,0xc3),
        'boundary-getter':(0xffffffff80bccc10,13),
        'preload-consumer':(0xffffffff80bc72a0,0x10a),
        'diagnostic-site':(0xffffffff804d0167,0x57)}
    objdump=tool('objdump',[])
    readelf=tool('readelf',[])
    independent=[]
    for name,(va,size) in windows.items():
        off=file_offset(loads,va,size);path=build/(name+'.bin');path.write_bytes(data[off:off+size])
        x=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',
                          f'--adjust-vma={va}',str(path)],capture_output=True,check=True,timeout=15)
        listing=x.stdout.decode(errors='replace').replace(str(path),'<read-only-original-window>')
        (OUT/(name+'.txt')).write_text(listing,encoding='utf-8')
        independent.append(dict(window=name,va=va,bytes=size,sha256=sha256(path)))
        # Both decoders must place and encode every admitted instruction identically.
        if name in ('entry','init-prefix'):
            for row in (entry if name=='entry' else init):
                line=next((line for line in listing.splitlines() if line.startswith(f"{row['rip']:x}:")),None)
                assert line is not None
                assert ''.join(line.split('\t')[1].split())==row['bytes_hex']
    result=subprocess.run([readelf,'-h','-l','-d',str(KERNEL)],capture_output=True,timeout=15)
    (OUT/'readelf.txt').write_bytes(result.stdout+result.stderr)
    # Unique nonzero content anchors locate the previously observed discontinuity.
    ro=next(s for s in loads if s['flags']==4);index=defaultdict(list)
    for off in range(0,min(len(kd),80<<20)-4095,4096):
        page=kd[off:off+4096]
        if any(page):index[hashlib.sha256(page).digest()].append(off)
    anchors=[]
    for off in range(0,ro['filesz']-4095,4096):
        page=data[ro['offset']+off:ro['offset']+off+4096]
        hits=index.get(hashlib.sha256(page).digest(),[]) if any(page) else []
        if len(hits)==1:anchors.append(dict(elf_ro_offset=off,kdata_offset=hits[0],adjustment=hits[0]-off))
    changes=[]
    for i,a in enumerate(anchors):
        if not i or a['adjustment']!=anchors[i-1]['adjustment']:
            changes.append(dict(previous=anchors[i-1] if i else None,next=a))
    discontinuity_pages=[]
    for change in changes:
        if change['previous'] is None:continue
        for at in range(change['previous']['elf_ro_offset'],change['next']['elf_ro_offset']+1,4096):
            page=data[ro['offset']+at:ro['offset']+at+4096]
            discontinuity_pages.append(dict(elf_ro_offset=at,elf_file_offset=ro['offset']+at,
                sha256=hashlib.sha256(page).hexdigest(),nonzero_bytes=sum(bool(b) for b in page),
                exact_nonnearby_or_nearby_kdata_page_hits=index.get(hashlib.sha256(page).digest(),[])))
    bad=[r for r in rs if not r['target_in_declared_load_memory']]
    examples=[]
    for r in bad[:6]:
        va=r['addend']&MASK
        try:
            off=file_offset(loads,va,1);excerpt=data[off:off+80].split(b'\0')[0]
        except ValueError:excerpt=b''
        examples.append(dict(target=r['target'],addend=va,
            printable_excerpt=excerpt.decode('ascii') if excerpt and all(32<=b<127 for b in excerpt) else None))
    plan=prefix_plan(c,entry,init)
    saved=[]
    for va,meaning in ((0xffffffff8446d230,'Second argument after shift'),
                       (0xffffffff8446d238,'Saved qword read from 0x9bf4c'),
                       (0xffffffff8446d240,'Saved qword read from 0x9bf54'),
                       (0xffffffff8446d248,'Saved qword read from 0x9b6f4'),
                       (0xffffffff844a6b80,'32-bit selector derived from 0x9bf4c')):
        saved.append(dict(link_va=va,observed_consumer=meaning,
            alignment_hypotheses=[dict(adjustment=a,kdata_offset=va-ro['vaddr']+a,
                qword=struct.unpack_from('<Q',kd,va-ro['vaddr']+a)[0]) for a in (0,-4096)],
            original_entry_value_authenticated=False))
    write_json(OUT/'prefix-plan.json',dict(schema='globe700-admitted-prefix-v1',kernel_sha256=EXPECTED,
        entry=entry,init=init,unexecuted_boundary=boundary,plan=plan,
        rationale='All admitted operands are file-backed instructions, mapped stack or declared BSS; arguments only copied/shifted, never dereferenced. Stop before unknown low-memory read. No ELF correction or relocation required by this prefix.'))
    report=dict(schema='globe700-layout-investigation-v1',inputs=before,
        independent_parsers_agree_on_every_rela=True,geometry=geom,
        program_headers=c['program_headers'],dynamic=c['dynamic'],
        boundary_getter=dict(address=0xffffffff80bccc10,returns= getter_target,
            meaning='Boundary value is embedded in original code; exact symbol name unverified'),
        out_of_load_examples=examples,
        pointer_votes=[dict(adjustment=a,votes=pointer_correspondence(kd,rs,ro['vaddr'],a)) for a in (0,-4096,4096)],
        unique_nonzero_ro_page_anchor_counts=dict(Counter(a['adjustment'] for a in anchors)),
        unique_ro_anchor_transitions=changes,
        ro_discontinuity_page_evidence=discontinuity_pages,
        saved_low_metadata_candidates=saved,
        entry_contract=dict(first_argument_behavior='PFN -> left shift 12 -> metadata consumer via CFI-checked thunk at 0xffffffff804b2440 -> 0xffffffff80bc72a0; consumer searches elf kernel/elf64 kernel',
            second_argument_behavior='PFN -> left shift 12 -> saved global 0xffffffff8446d230; subsequently used in allocation/stack address arithmetic',
            labels='modulep and physfree/kernend are strong FreeBSD-derived interpretations, not recovered Sony symbol names or original values',
            first_unknown_read=0x9bf4c,unknown_reads=[0x9bf4c,0x9bf54,0x9b6f4],
            gs_base_not_consumed_by_admitted_prefix=True,
            runtime_saved_fields_are_not_a_coherent_loader_checkpoint=True),
        tail_interpretation='Out-of-load RELA includes code sites, diagnostic format strings and other out-of-load objects. Role and allocation policy unknown; a zero-filled extension alone is not a validated repair.',
        alignment_interpretation='p_align is congruence, not permission to infer missing initialized content or enlarge p_memsz to cover arbitrary objects.',
        prefix_plan=plan,independent_windows=independent,
        tools=dict(capstone=capstone_version,pyelftools=elftools_version,objdump_sha256=sha256(objdump),readelf_sha256=sha256(readelf)),
        original_header_fixed=False,kdata_used_as_boot_state=False,relocations_applied=False,
        authentic_full_handoff_reconstructed=False)
    assert before==[dict(path=str(p),sha256=sha256(p),mtime_ns=p.stat().st_mtime_ns) for p in (KERNEL,kdpath)]
    write_json(OUT/'analysis.json',report)
    print(json.dumps(dict(geometry=geom,anchor_transitions=changes,prefix_plan=plan),indent=2))


if __name__=='__main__':main()
