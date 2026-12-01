"""Bind retained REA/Ghidra observations to original Globe 7.00 byte anchors."""
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.globe_handoff_probe import decoder

out=ROOT/'evidence/experimental-hv/rea'
def load(name):
    raw=(out/(name+'.json')).read_bytes()
    return json.loads(raw.decode('utf-16') if raw[:2] in (b'\xff\xfe',b'\xfe\xff') else raw.decode('utf-8-sig'))
observations={name:load(name) for name in ('caller','wrapper','rollback','mailbox','wrapper-dossier','wrapper-xrefs','caller-xrefs','rollback-xrefs')}
assert sha256(KERNEL)==EXPECTED
for name,r in observations.items():
    assert r['provider']['id']=='ghidra'
    assert r['subject']['digest']['sha256']=='c16947c359fad8006d68454f1f8cd8a4660c9ad302b62def8c9cb891ed7bf828'
caller=observations['caller']['normalized_result'];dossier=observations['wrapper-dossier']['normalized_result']
assert '0x642' in caller and '0x75,10000000,10000000' in caller
assert 'analyst_hv_ffffffff80dc24f0(param_1)' in caller and 'iVar3 = 5' in caller
assert dossier['procedure']['body']['total_bytes']==21
data=KERNEL.read_bytes();loads=[s for s in inspect_elf64(KERNEL)['program_headers'] if s['type']==1]
anchors=[]
for name,start,size in [('wrapper',0xffffffff80dc24d0,21),('rollback',0xffffffff80dc24f0,18),('caller',0xffffffff8050b570,380)]:
    off=file_offset(loads,start,size);raw=data[off:off+size]
    anchors.append(dict(name=name,address=start,file_offset=off,bytes_hex=raw.hex(),
        instructions=[dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str) for i in decoder().disasm(raw,start)]))
assert anchors[0]['bytes_hex']=='554889e5534889f189fbb8140000000f01d95b5dc3'
assert observations['wrapper-xrefs']['normalized_result']==['0xffffffff8050b615']
reference=(__import__('pathlib').Path(__file__).resolve().parents[1]/'third_party/ps5-kernel-qemu')
public=json.loads((reference/'ps5_wp1/wp1_1_hypercalls.json').read_text())
wrappers=[w for w in public['wrappers'] if any(e.get('val') in (20,21) for e in w['eax_at_vmmcall'])]
result=dict(schema='experimental-hv-sony-contract-v1',original_kernel_sha256=EXPECTED,
    rea_ghidra_observations={name:dict(path=str(out/(name+'.json')),evidence_id=r['evidence_id'],provider=r['provider'],
        sha256=sha256(out/(name+'.json')),limitations=r['limitations']) for name,r in observations.items()},
    original_byte_anchors=anchors,
    facts=dict(selector=0x14,rollback_selector=0x15,wrapper=0xffffffff80dc24d0,caller=0xffffffff8050b570,
        inputs=dict(rax='0x14',rbx='zero-extended EDI, TMR id in this caller',rcx='RSI, caller address',rdx='caller length preserved'),
        allowed_caller_ids=[1,6,9,10],address_and_length_alignment=65536,invalid_input_local_return=22,
        first_stage='Call wrapper 0x14. Nonzero EAX is logged and propagated; zero advances only to the next stage.',
        descriptor=dict(bytes=32,fields={'0x00':'size=0x20','0x04':'completion/result field initially zero','0x08':'id','0x0c':'zero','0x10':'address u64','0x18':'length u64'}),
        second_stage='Submit descriptor through 8050B6F0 with command 0x75 and two limits of 10000000; caller checks AL and descriptor+4.',
        completed_local_path='Only AL nonzero and descriptor+4 zero select the caller return zero.',
        failure_path='Second-stage failure invokes wrapper 0x15 with the id, then returns local error 5.',
        wrapper_actual_return='No post-VMMCALL MOV EAX. The returned register value is supplied by the unknown platform service.'),
    hypotheses=['The two hypercalls delimit a hypervisor ownership/page-table transition around PSP/TMR registration.',
        'Selector 0x15 is a compensating restoration/cleanup operation on this failure path; actual hardware effects are unobserved.'],
    unknown=['Authentic hypervisor dispatch code and full selector 0x14/0x15 contracts','NPT/IOMMU and ownership transitions',
        'Synchronization, cache rules, errors and atomicity','Actual PSP mailbox register addresses/behavior and completion effects'],
    decompiler_caveat='Wrapper pseudocode says return 0x14/0x15 because the opaque VMMCALL user-op does not model output clobbers. This is not evidence of a constant service result or recovered function signature.',
    xref_coverage='Observed ReferenceManager edges in a targeted existing-project copy; not a complete whole-kernel caller inventory.',
    public_comparison=dict(reference_firmware='13.60 according to the local WP1 report; source dump provenance not re-authenticated here',
        current_firmware='Globe 7.00, original ELF byte anchors above',wrappers=wrappers,
        matching='Selectors 0x14/0x15 and RCX<-RSI / EBX<-EDI marshalling match. Linked addresses and instruction ordering differ.',
        missing='No authenticated hypervisor/PSP implementation; semantic labels and return-zero kernel patches do not establish effects.',
        files={str(reference/f):sha256(reference/f) for f in ('README.md','ps5_wp1/wp1_report.md','ps5_wp1/wp1_1_hypercalls.json','scripts/wp3_3_build.py')}),
    sony_service_implemented=False,original_sony_execution_advanced=False)
write_json(out/'contract.json',result)
print(json.dumps(dict(rea_observations=len(observations),selector=20,rollback_selector=21,original_anchors_verified=True)))
