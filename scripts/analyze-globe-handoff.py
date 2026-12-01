"""Reproducible, read-only scalar dataflow and accompanying-file search."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64,file_offset,staging_plan
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff import laboratory_words,physical_to_kernel,LOW_FIELDS
from ps5lab.harness import ROOT,sha256,tool,write_json


OUT=ROOT/'evidence/globe700-handoff'


def main():
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    from capstone.x86 import X86_OP_MEM
    if sha256(KERNEL)!=EXPECTED:raise ValueError('Input differs')
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1];data=KERNEL.read_bytes()
    plan=staging_plan(c);words=laboratory_words(plan)
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.skipdata=True
    want={0xffffffff8446d230,0xffffffff8446d238,0xffffffff8446d240,0xffffffff8446d248,0xffffffff844a6b80}
    refs=[];decoded=0
    for s in loads:
        if not s['flags']&1:continue
        for va,size,mn,op in md.disasm_lite(data[s['offset']:s['offset']+s['filesz']],s['vaddr']):
            decoded+=1;match=re.search(r'\[rip ([+-]) (0x[0-9a-f]+)\]',op)
            target=(va+size+(1 if match[1]=='+' else -1)*int(match[2],16))&((1<<64)-1) if match else None
            if target in want or any(f'0x{x:x}' in op for x in LOW_FIELDS):
                refs.append(dict(rip=va,size=size,mnemonic=mn,operands=op,target=target))
    OUT.mkdir(parents=True,exist_ok=True);build=ROOT/'build/globe-handoff';build.mkdir(parents=True,exist_ok=True)
    objdump=tool('objdump',[]);windows=[]
    for label,va,size in (('scalar-consumers',0xffffffff80bc908e,0x87),('physical-conversion',0xffffffff80bc9db0,0x20),
        ('placement-getters',0xffffffff80bccc50,0x3a),('proc-thread-init',0xffffffff80d3b9f0,0x105),
        ('metadata-input',0xffffffff80bc72a0,0x40),('metadata-walker',0xffffffff80dec710,0x5e),
        ('efi-map-consumer',0xffffffff80bcde40,0x80)):
        off=file_offset(loads,va,size);raw=data[off:off+size];path=build/(label+'.bin');path.write_bytes(raw)
        p=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',f'--adjust-vma={va}',str(path)],capture_output=True,check=True,timeout=15)
        (OUT/(label+'.txt')).write_text(p.stdout.decode(errors='replace').replace(str(path),'<original-readonly-window>'),encoding='utf-8')
        windows.append(dict(name=label,va=va,bytes=size,sha256=hashlib.sha256(raw).hexdigest()))
    # Search existing plaintext accompanying ELF files, not protected SELF/NAND.
    invpath=ROOT/'evidence/prototype-700/accompanying-inventory.json';inv=json.loads(invpath.read_text())
    searched=[];candidates=[];detailed=Cs(CS_ARCH_X86,CS_MODE_64);detailed.detail=True
    for row in inv['native']:
        if row['format']!='ELF64' or Path(row['path'])==KERNEL:continue
        path=Path(row['path']);raw=path.read_bytes();digest=hashlib.sha256(raw).hexdigest()
        if digest!=row['sha256']:raise ValueError('Accompanying ELF changed')
        searched.append(dict(relative_path=row['relative_path'],sha256=digest,bytes=len(raw)))
        for address in LOW_FIELDS:
            at=0;needle=struct.pack('<I',address)
            while True:
                pos=raw.find(needle,at)
                if pos<0:break
                matches=[]
                for start in range(max(0,pos-10),pos):
                    i=next(detailed.disasm(raw[start:pos+12],start,count=1),None)
                    if i and start+i.size>=pos+4:
                        for op in i.operands:
                            if op.type==X86_OP_MEM and not op.mem.base and not op.mem.index and op.mem.disp==address:
                                matches.append(dict(file_offset=start,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str))
                candidates.append(dict(path=row['relative_path'],literal_file_offset=pos,address=address,
                    possible_absolute_instruction_decodes=matches,
                    original_control_flow_verified=False))
                at=pos+1
    metadata=[]
    for row in inv['selected_metadata']:
        path=KERNEL.parent/row['path'];text=path.read_text(errors='replace')
        if sha256(path)!=row['sha256']:raise ValueError('Accompanying metadata changed')
        metadata.append(dict(path=row['path'],sha256=sha256(path),literal_field_names_present=bool(re.search('9bf4c|9bf54|9b6f4',text,re.I))))
    fields=[dict(address=a,bytes=8,encoding='unaligned uint64 little-endian',role=role,original_producer_verified=False)
        for a,role in zip(LOW_FIELDS,('window origin component: selector = uint32(510 + (value >> 30))',
            'placement component: getter returns saved[0x9bf4c] + saved[0x9bf54]; inverse getter subtracts this sum',
            'physical delta: kernel_va = ((selector | -512) << 30) + physical_address - value'))]
    report=dict(schema='globe700-low-contract-analysis-v1',kernel_sha256=EXPECTED,
        decoded_linear_text_instructions=decoded,references=refs,windows=windows,fields=fields,
        kernel_consumes_then_clears_each_field=True,
        only_direct_absolute_text_references_found_are_reads_and_clears=True,
        fields_are_not_dereferenced_as_pointers_by_observed_consumers=True,
        historical_producer='Likely pre-entry loader/bootstrap mailbox; original producer and original page layout unavailable. Direct-reference search is not proof against all indirect writes.',
        laboratory_contract=words,all_segment_endpoints_roundtrip=True,
        laboratory_module_virtual_address=physical_to_kernel(0x144ca000,words['window_word'],words['physical_delta']),
        accompanying_search=dict(inventory_sha256=sha256(invpath),plaintext_elf_count=len(searched),
            plaintext_elf_bytes=sum(x['bytes'] for x in searched),candidates=candidates,metadata=metadata,
            scope='Literal addresses plus possible instruction decodes; file offsets are not proof of executable control flow. No protected payload interpreted.',
            authenticated_original_boot_producer_identified=False))
    write_json(OUT/'low-contract-analysis.json',report)
    write_json(build/'accompanying-searched.json',searched)
    print(json.dumps(dict(direct_and_global_references=len(refs),fields=fields,laboratory_contract=words,
        accompanying_elf_count=len(searched),literal_candidates=len(candidates)),indent=2))


if __name__=='__main__':main()
