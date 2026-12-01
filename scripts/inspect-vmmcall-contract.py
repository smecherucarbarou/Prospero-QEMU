"""Bounded original caller/return-path evidence, without inventing a service ABI."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))

from capstone.x86 import X86_OP_MEM,X86_REG_RIP
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff_probe import decoder
from ps5lab.harness import sha256,write_json

p=argparse.ArgumentParser();p.add_argument('--output',type=Path,required=True);args=p.parse_args()
assert sha256(KERNEL)==EXPECTED
data=KERNEL.read_bytes();loads=[s for s in inspect_elf64(KERNEL)['program_headers'] if s['type']==1]
windows=[];strings=[]
for name,start,end in [('wrapper',0xffffffff80dc24d0,0xffffffff80dc24e5),
                       ('dispatcher',0xffffffff8050b570,0xffffffff8050b6f0),
                       ('pending-operation-loop',0xffffffff807fa780,0xffffffff807fa806)]:
    off=file_offset(loads,start,end-start);raw=data[off:off+end-start];decoded=list(decoder().disasm(raw,start))
    windows.append(dict(name=name,start=start,end=end,file_offset=off,bytes_hex=raw.hex(),
        instructions=[dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str) for i in decoded]))
    for i in decoded:
        if i.mnemonic!='lea':continue
        for op in i.operands:
            if op.type!=X86_OP_MEM or op.mem.base!=X86_REG_RIP:continue
            va=i.address+i.size+op.mem.disp
            try:off=file_offset(loads,va,1)
            except ValueError:continue
            value=data[off:off+160].split(b'\0')[0]
            if not value or any(b<9 or b>126 for b in value):continue
            strings.append(dict(reference_rip=i.address,virtual_address=va,file_offset=off,text=value.decode('ascii')))
assert data[file_offset(loads,0xffffffff80dc24da,5):file_offset(loads,0xffffffff80dc24da,5)+5]==bytes.fromhex('b814000000')
assert any(s['text']=='psp_mbox_map_tmr' for s in strings)
qemu_sources={}
for source,needle in [('target/i386/tcg/translate.c','case 0xd9: /* VMMCALL */'),
                       ('target/i386/tcg/system/svm_helper.c','void helper_vmmcall'),
                       ('target/i386/tcg/system/misc_helper.c','case MSR_EFER:')]:
    path=(__import__('pathlib').Path(__file__).resolve().parents[1]/'third_party/qemu')/source;text=path.read_text();at=text.index(needle)
    qemu_sources[source]=dict(path=str(path),sha256=sha256(path),excerpt=text[at:at+(400 if 'misc_' not in source else 1200)])
reference_root=(__import__('pathlib').Path(__file__).resolve().parents[1]/'third_party/ps5-kernel-qemu')
reference_files=['ps5_wp1/wp1_report.md','ps5_wp1/wp1_1_hypercalls.json','scripts/wp3_3_build.py']
reference=json.loads((reference_root/reference_files[1]).read_text())
related=[w for w in reference['wrappers'] if any(e.get('val') in (20,21) for e in w.get('eax_at_vmmcall',[]))]
result=dict(schema='sony-vmmcall-local-contract-audit-v1',kernel_sha256=EXPECTED,
    local_reference_review=dict(files={str(reference_root/f):sha256(reference_root/f) for f in reference_files},
        wrappers=related,classification='Other linked addresses/artifact; wrapper reconstruction, not an authenticated hypervisor handler.',
        return_zero_patch_present='wp3_3_build.py substitutes 0F01D9 with 31C090; it was read only and never run or adopted.',
        faithful_service_contract_found=False),
    original_windows=windows,original_caller_strings=strings,inspected_local_qemu_source=qemu_sources,
    confirmed=dict(selector=0x14,selector_decimal=20,suboperation_register='EBX <- EDI',
        first_argument='RCX <- RSI',second_argument='RDX preserved',
        wrapper_return='Pop RBX, pop RBP, RET. Caller tests EAX, nonzero logs unmap HV PT failed.',
        caller_name_from_original_literal='psp_mbox_map_tmr',accepted_ids=[1,6,9,10],
        address_and_length_alignment=65536,subsequent_zero_return_path='Builds a 0x20-byte descriptor and calls 8050B6F0 with ESI=0x75; a zero EAX alone is not sufficient to complete the operation.'),
    hypothesis='The caller requests a hypervisor page-table unmap before a PSP/TMR operation, based on its original error string and subsequent descriptor path.',
    unknown=['Authenticated hypervisor ABI and dispatch table','Permitted TMR IDs and complete ownership transitions',
        'Stage-2/NPT/IOMMU effects, synchronization, granularity and cache rules','Return codes and failure atomicity',
        'PSP mailbox command completion and hardware side effects'],
    minimum_evidence=['Matching firmware hypervisor handler or documented ABI',
        'Trusted before/after traces including memory ownership, second-stage tables and result codes',
        'Independent tests for valid and invalid ranges, IDs, errors and atomic side effects'],
    compatibility_service_implemented=False,security_response_fabricated=False,new_sony_execution=False)
write_json(args.output,result)
print(json.dumps(dict(selector_hex=hex(0x14),caller='psp_mbox_map_tmr',service_contract_implemented=False)))
