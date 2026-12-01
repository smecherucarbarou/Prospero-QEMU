"""Recover and cross-check the existing runtime preload record list offline."""
import hashlib
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.preload_metadata import parse_preload,parse_efi_map
from ps5lab.harness import ROOT,sha256,write_json


def main():
    kdpath=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin';kd=kdpath.read_bytes()
    if sha256(KERNEL)!=EXPECTED or hashlib.sha256(kd).hexdigest()!='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e':
        raise ValueError('Original input differs')
    needle=struct.pack('<II',1,7)+b'kernel\0';candidates=[];at=0
    while True:
        at=kd.find(needle,at)
        if at<0:break
        try:
            records,length=parse_preload(kd,at)
            if records[1]['tag']==2 and records[1]['payload']==b'elf kernel\0':candidates.append((at,records,length))
        except ValueError:pass
        at+=1
    if len(candidates)!=1:raise ValueError('No unique structurally validated preload list')
    offset,records,length=candidates[0];bytag={r['tag']:r for r in records}
    if len(bytag)!=len(records):raise ValueError('Duplicate record tags need interpretation')
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1]
    base=min(s['vaddr'] for s in loads);end=max(s['vaddr']+s['memsz'] for s in loads)
    q=lambda tag:struct.unpack('<Q',bytag[tag]['payload'])[0]
    runtime_base=q(3);span=q(4);bias=runtime_base-base
    embedded=bytag[0x8002]['payload']
    if len(embedded)!=64 or embedded[:7]!=b'\x7fELF\x02\x01\x01':raise ValueError('Invalid embedded ELF header')
    entry=struct.unpack_from('<Q',embedded,24)[0];dynamic=q(0x8005)
    link_dynamic=next(s['vaddr'] for s in c['program_headers'] if s['type']==2)
    assert span==end-base and entry-c['entry']==bias and dynamic-link_dynamic==bias
    original=KERNEL.read_bytes()[:64];normalized=bytearray(embedded);struct.pack_into('<Q',normalized,24,c['entry'])
    assert bytes(normalized)==original
    efi=parse_efi_map(bytag[0x9004]['payload'])
    free=[e for e in efi['entries'] if e['type']==7]
    rows=[]
    for r in records:
        row={k:r[k] for k in ('tag','size','offset')};raw=r['payload'];row['sha256']=hashlib.sha256(raw).hexdigest()
        if r['tag'] in (1,2):row['string']=raw.rstrip(b'\0').decode('ascii')
        elif len(raw)==8:row['qword']=struct.unpack('<Q',raw)[0]
        rows.append(row)
    out=ROOT/'evidence/globe700-handoff';out.mkdir(parents=True,exist_ok=True)
    build=ROOT/'build/globe-handoff';build.mkdir(parents=True,exist_ok=True)
    blob=kd[offset:offset+length];(build/'recovered-preload.bin').write_bytes(blob)
    report=dict(schema='globe700-recovered-runtime-preload-v1',kdata_sha256=sha256(kdpath),offset=offset,
        bytes=length,sha256=hashlib.sha256(blob).hexdigest(),records=rows,
        cross_validation=dict(record_name_and_type_match=True,runtime_kernel_base=runtime_base,
            kernel_span=span,declared_pt_load_span=end-base,exact_span_agreement=True,
            shared_bias_for_base_entry_and_dynamic=bias,
            embedded_header_identical_except_entry_rebase=True,
            end_of_preload_physical=q(0x8008),environment_physical=q(0x8006)),
        efi=efi,conventional_memory_bytes=sum(e['pages']*4096 for e in free),
        conventional_memory_highest_end=max(e['end'] for e in free),
        conventional_extents_exceeding_lab_512m=sum(e['end']>512<<20 for e in free),
        relocation_implication='Runtime preload SIZE independently agrees with declared PT_LOAD footprint. Simply extending BSS across the out-of-load RELA group would include memory outside that footprint; no historical load-policy proof for such extension.',
        next_handoff_requirements=['Relocate/encode only understood metadata address fields for the actual laboratory physical map',
            'Supply an EFI map describing actual guest RAM/reservations/devices; captured physical topology cannot be replayed on 512 MiB PC guest',
            'Reserve and map metadata plus original-kernel-requested bootstrap stack without claiming missing external objects were recovered'],
        runtime_capture_is_original_cpu_checkpoint=False,replayed_in_qemu=False,originals_modified=False)
    write_json(out/'recovered-preload.json',report)
    print(json.dumps(dict(offset=hex(offset),bytes=length,records=len(records),kernel_span=hex(span),
        independently_matches_declared_load_span=True,bias=hex(bias),efi_descriptors=len(efi['entries']),
        free_memory_gib=report['conventional_memory_bytes']/(1<<30),not_replayed_in_qemu=True),indent=2))


if __name__=='__main__':main()
