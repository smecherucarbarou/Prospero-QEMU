"""Finite kernel-side descriptor contract, anchored in REA and original ELF bytes."""
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_handoff_probe import decoder
from ps5lab.harness import ROOT,sha256,write_json

out=ROOT/'evidence/experimental-hv-descriptor/rea'
observations={n:json.loads((out/(n+'.json')).read_text()) for n in ('caller','mailbox','address-conversion','clear')}
assert sha256(KERNEL)==EXPECTED
data=KERNEL.read_bytes();loads=[x for x in inspect_elf64(KERNEL)['program_headers'] if x['type']==1]
windows=[('caller',0xffffffff8050b570,380),('wrapper',0xffffffff80dc24d0,21),('compensator',0xffffffff80dc24f0,18),
         ('mailbox',0xffffffff8050b6f0,513),('address-conversion',0xffffffff80aa59a0,177),('clear',0xffffffff80494140,66)]
anchors=[];instructions={}
for name,address,size in windows:
    offset=file_offset(loads,address,size);raw=data[offset:offset+size]
    rows=[dict(rip=hex(i.address),bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str) for i in decoder().disasm(raw,address)]
    instructions.update((int(i['rip'],16),i) for i in rows)
    assert sum(len(bytes.fromhex(i['bytes_hex'])) for i in rows)==size
    anchors.append(dict(name=name,address=hex(address),file_offset=offset,size=size,bytes_hex=raw.hex(),instructions=rows))
references={}
for name,r in observations.items():
    assert r['provider']['id']=='ghidra' and r['subject']['digest']['sha256']=='c16947c359fad8006d68454f1f8cd8a4660c9ad302b62def8c9cb891ed7bf828'
    for line in r['normalized_result']['assembly']:assert int(line.split(':')[0],16) in instructions
    references[name]=dict(path=str((out/(name+'.json')).relative_to(ROOT)),sha256=sha256(out/(name+'.json')),
        evidence_id=r['evidence_id'],provider=r['provider'],limitations=r['limitations'])
assert len(observations['mailbox']['normalized_result']['assembly'])==142
def ins(suffix):return instructions[0xffffffff00000000|suffix]
def field(offset,width,source,value,dependency,access,meaning):
    return dict(offset=offset,width=width,source_instructions=[ins(a) for a in source],initial_value_or_expression=value,
        dependency=dependency,kernel_access=access,verified_meaning=meaning,confidence='direct original instructions; platform meaning remains unknown')
fields=[
    field(0,4,[0x8050b664],'0x20','RBX descriptor pointer','write','Literal descriptor byte-count representation'),
    field(4,4,[0x8050b645,0x8049416d,0x80494174,0x8050b686,0x8050b689],'0 via enclosing 64-byte clear',
          'Cleared stack storage; later loaded into EDX','write initialization, read after mailbox return','Zero compared as local completion/result condition; external writer unobserved'),
    field(8,4,[0x8050b66a],'R15D = incoming EDI','Caller argument 1; accepted values 1,6,9,10','write','Copy of caller identifier; PSP interpretation unknown'),
    field(12,4,[0x8050b66e],'0','Immediate zero','write','Unknown; do not assign security or ownership semantics'),
    field(16,8,[0x8050b675],'R12 = incoming RSI','Caller argument 2; low 16 bits checked zero','write','Same address-valued input passed as RCX to hypercall 0x14; address-space contract unproven'),
    field(24,8,[0x8050b679],'R14 = incoming RDX','Caller argument 3; low 16 bits checked zero','write','Same length-valued input passed as RDX to hypercall 0x14; platform validation unknown'),
]
events=[
    ('hypercall-0x14',[0x8050b60c,0x8050b60f,0x8050b612,0x8050b615,0x80dc24d5,0x80dc24d8,0x80dc24da,0x80dc24df,0x8050b61a,0x8050b61c],
     'After input checks: EDI=id, RSI=address, RDX=length. Wrapper sets EBX=EDI, RCX=RSI, EAX=0x14. Nonzero EAX is propagated, no descriptor submission or 0x15 on this path.'),
    ('descriptor-clear-and-populate',[0x8050b63c,0x8050b640,0x8050b645,0x8050b64a,0x8050b65d,0x8050b664,0x8050b66a,0x8050b66e,0x8050b675,0x8050b679],
     'Only after EAX=0: clear [RBP-0x70,RBP-0x30), select RBX=(RBP-0x50)&~31, write the six observed fields. Descriptor is wholly inside cleared stack storage.'),
    ('mailbox-command-0x75',[0x8050b64e,0x8050b653,0x8050b658,0x8050b661,0x8050b67d,0x8050b7f0,0x8050b7f5,0x8050b7ff],
     'RDI=descriptor virtual stack pointer, ESI=0x75, EDX=ECX=10000000. Mailbox helper converts descriptor address, writes returned 64-bit representation at mailbox+4, then command bits 16..23 at mailbox+0.'),
    ('check-return-and-word04',[0x8050b682,0x8050b684,0x8050b686,0x8050b689,0x8050b68b],
     'AL must be nonzero AND descriptor+4 must equal zero to take local success. Neither proves an observed PSP memory operation.'),
    ('compensate-0x15',[0x8050b6b9,0x8050b6bc,0x80dc24f5,0x80dc24f7,0x80dc24fc],
     'Mailbox false/timeout or nonzero descriptor+4 invokes selector 0x15 with EBX=id; its EAX is ignored and local result becomes 5.'),
]
cfg={n:r['normalized_result']['basic_blocks'] for n,r in observations.items()}
flow={}
relevant={i['rip'] for f in fields for i in f['source_instructions']}
for name,r in observations.items():
    v=r['normalized_result']['native_value_flow'];assert v['available'] and not v['limits_reached']
    flow[name]=dict(provenance=v['provenance'],limits=v['limits'],limits_reached=v['limits_reached'],
        operations=[x for x in v['operations'] if x['address'] in relevant],
        note='Selected high-p-code only; dead/eliminated operations are retained as reported, not promoted to dynamic facts')
result=dict(schema='kernel-side-descriptor-contract-v1',original_kernel_sha256=EXPECTED,rea=references,original_byte_anchors=anchors,
    bounded_cfg=cfg,selected_data_flow=flow,
    descriptor=dict(size=32,alignment=32,storage='Kernel stack; no allocation in this function',
        selected_pointer='align_down(RBP-0x50,32)',clear_range='[RBP-0x70,RBP-0x30)',fields=fields),
    kernel_sequence=[dict(event=name,instructions=[ins(a) for a in addresses],effect=effect) for name,addresses,effect in events],
    address_representation=dict(descriptor_to_mailbox_helper='Virtual stack pointer in RDI, directly demonstrated by LEA from RBP',
        submitted_mailbox_value='Return of 80AA59A0 stored as 64 bits at mailbox+4',
        conversion_evidence='DMAP range subtracts computed DMAP base; alternate path extracts entry frame bits with 0xffffffffff000 and combines VA offsets 0x3fff or 0x1fffff',
        confidence='Physical-address extraction is strongly supported by original arithmetic; actual descriptor PA and hardware consumption not dynamically observed',
        hypercall_address_input='Independent caller address-valued RSI/RCX, NOT the later stack descriptor pointer; its platform address-space contract is unknown'),
    constraints=dict(ids=[1,6,9,10],address_alignment=65536,length_alignment=65536,
        no_local_checks=['No explicit nonzero length check','No local upper length bound','No demonstrated page ownership or authorization check in this wrapper'],
        invalid_input_return=22,stage1_error='Propagate nonzero EAX from 0x14',stage2_error=5,
        descriptor_completion='AL != 0 and u32[descriptor+4] == 0'),
    mailbox_observations=dict(guard='Bit30 at mailbox+0 rejects before submission',ready='Bit31 set and bits16..23 zero before submission',
        command=0x75,argument_write_width=8,argument_offset=4,command_write_width=4,command_offset=0,
        completion='Poll until bits16..23 zero; original tail sets BL=1 at 8050B8ED and returns EBX at 8050B8DC',
        timeouts='Both caller-provided loop limits are 10000000; no wall-clock unit or hardware timing authenticity claimed'),
    directly_verified_kernel_effects=['Own stack descriptor initialization','Calls and conditional return paths','Mailbox pointer/command writes in original code, not reached in current Sony runtime'],
    evidence_supported_hypotheses=['0x15 compensates the first-stage 0x14 operation after second-stage failure',
        '80AA59A0 converts a kernel virtual address into a physical address representation'],
    unknown_platform_effects=['Actual 0x14/0x15 dispatch implementations, outputs beyond EAX and error taxonomy',
        'PSP command 0x75 interpretation, completion writes, authorization and security state',
        'Actual TMR mapping, NPT/IOMMU changes, memory ownership and lifetime guarantees',
        'Cache coherency, synchronization, hardware mailbox register behavior and timing'],
    decompiler_caveat='Opaque VMMCALL user-op does not model returned RAX; wrapper pseudocode return 0x14/0x15 is not a service-result guarantee',
    laboratory_separation=dict(selector=0x4c480003,operation=1,format='Same independently established <IIIIQQ representation; opaque0c untouched',
        behavior='Original bounded owned-memory fill plus lab-only marker 0x4c414201; mode1 stages then rolls back',
        no_sony_selectors=True,no_psp_state=True,no_tmr_mapping_claim=True),
    sony_service_implemented=False,original_sony_execution_advanced=False,latest_sony_rip='0xffffffff80dc24df')
write_json(out/'descriptor-contract.json',result)
print(json.dumps(dict(fields=len(fields),cfg_blocks={n:len(v) for n,v in cfg.items()},original_bytes_verified=True)))
