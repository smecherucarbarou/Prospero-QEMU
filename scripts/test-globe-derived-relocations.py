"""Local, nonexecuted derived memory images; original ELF is read-only.

Compares destination-only and pointer-range hypotheses. Structural relocation
does not recover object contents or validate a historical Sony memory layout.
"""
import hashlib
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json


def derive(data,loads,relas,end,bias=0):
    low=min(s['vaddr'] for s in loads)
    if end<max(s['vaddr']+s['memsz'] for s in loads) or end-low>128<<20:
        raise ValueError('Invalid bounded derived extent')
    if any(r['type']!=8 or r['symbol'] or r['target']<low or r['target']+8>end for r in relas):
        raise ValueError('Uncovered or unsupported relocation')
    targets=sorted(r['target'] for r in relas)
    if any(b<a+8 for a,b in zip(targets,targets[1:])):raise ValueError('Overlapping relocation writes')
    image=bytearray(end-low)
    for s in loads:image[s['vaddr']-low:s['vaddr']-low+s['filesz']]=data[s['offset']:s['offset']+s['filesz']]
    for r in relas:struct.pack_into('<Q',image,r['target']-low,(r['addend']+bias)&((1<<64)-1))
    for r in relas:
        if struct.unpack_from('<Q',image,r['target']-low)[0]!=(r['addend']+bias)&((1<<64)-1):raise ValueError('Relocation readback differs')
    return image


def main():
    from elftools.elf.elffile import ELFFile
    if sha256(KERNEL)!=EXPECTED:raise ValueError('Input differs')
    c=inspect_elf64(KERNEL);d=KERNEL.read_bytes();loads=[s for s in c['program_headers'] if s['type']==1];rs=c['relocations']
    with KERNEL.open('rb') as stream:
        other=list(ELFFile(stream).get_segment(5).get_relocation_tables()['RELA'].iter_relocations())
        assert [(r['r_offset'],r['r_addend']) for r in other]==[(r['target'],r['addend']) for r in rs]
    low=min(s['vaddr'] for s in loads);oldend=max(s['vaddr']+s['memsz'] for s in loads)
    writeend=max(r['target']+8 for r in rs)
    pointerend=(max(r['addend']&((1<<64)-1) for r in rs)+4096)&~4095
    build=ROOT/'build/globe-derived';build.mkdir(parents=True,exist_ok=True);out=ROOT/'evidence/globe700-handoff';out.mkdir(parents=True,exist_ok=True)
    cases=[]
    for label,end in (('destination-lower-bound',writeend),('pointer-address-lower-bound',pointerend)):
        image=derive(d,loads,rs,end);path=build/(label+'.bin');path.write_bytes(image)
        # Independent pyelftools records verify the actual serialized result.
        with path.open('rb') as f:
            for r in other:
                f.seek(r['r_offset']-low);assert struct.unpack('<Q',f.read(8))[0]==r['r_addend']&((1<<64)-1)
        outside=[r for r in rs if not low<=r['addend']&((1<<64)-1)<end]
        cases.append(dict(name=label,path=str(path),bytes=len(image),sha256=sha256(path),link_start=low,end=end,
            original_declared_end=oldend,all_67212_writes_read_back=True,
            pointers_outside_candidate=len(outside),extension_bytes=end-oldend,
            pointers_below_first_load=[dict(target=r['target'],addend=r['addend']&((1<<64)-1)) for r in outside if (r['addend']&((1<<64)-1))<low],
            pointers_above_candidate=sum((r['addend']&((1<<64)-1))>=end for r in outside),
            unrecovered_nonrelocation_extension_bytes=end-oldend-sum(8 for r in rs if r['target']>=oldend),
            extension_bytes_supplied_by_rela=sum(8 for r in rs if r['target']>=oldend),
            pointer_object_contents_recovered=False,original_headers_changed=False,executed=False))
    # Exercise a nonzero hypothetical load bias independently, without execution.
    shifted=derive(d,loads,rs,pointerend,0x200000)
    for r in other:
        assert struct.unpack_from('<Q',shifted,r['r_offset']-low)[0]==(r['r_addend']+0x200000)&((1<<64)-1)
    assert sha256(KERNEL)==EXPECTED
    result=dict(schema='globe700-derived-relocation-tests-v1',kernel_sha256=EXPECTED,cases=cases,
        nonzero_bias_case_verified=0x200000,total_relocation_writes_per_case=len(rs),
        conclusion='Both hypotheses serialize all relocation writes. Destination coverage alone leaves external pointer targets; pointer-address coverage still lacks object sizes, non-pointer fields and initialized contents. Neither image is a validated Sony load image.',
        derived_images_used_by_qemu=False,original_unchanged=True)
    write_json(out/'derived-relocations.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':main()
