"""Targeted original producers, fixed fields and ordering; no guest execution."""
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json,tool
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff_probe import decoder

OUT=ROOT/'evidence/globe700-mpbs'
MASK=(1<<64)-1


def main():
    from capstone.x86 import X86_OP_MEM,X86_OP_IMM,X86_REG_RIP
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);loads=[p for p in c['program_headers'] if p['type']==1];data=KERNEL.read_bytes();md=decoder()
    def instruction(at):
        off=file_offset(loads,at,15);return next(md.disasm(data[off:off+15],at,count=1))
    def row(at):
        i=instruction(at);return dict(rip=at,bytes_hex=i.bytes.hex(),assembly=f'{i.mnemonic} {i.op_str}')
    windows=[];build=ROOT/'build/early-paging';build.mkdir(exist_ok=True)
    objdump=tool('objdump',[])
    for name,a,b in [('mpbs-opaque-copy',0xffffffff808c44b0,0xffffffff808c44e3),
        ('mutable-cached-field',0xffffffff808c4510,0xffffffff808c451c),
        ('dmap-index-producer',0xffffffff80aa3521,0xffffffff80aa367f),
        ('post-efi-order',0xffffffff80bc9fde,0xffffffff80bca015),
        ('pmap-feature-gate',0xffffffff807b6d00,0xffffffff807b6d69),
        ('pmap-leaf-constructor',0xffffffff80aa4138,0xffffffff80aa41ac),
        ('bootstrap-scalars',0xffffffff80bc908e,0xffffffff80bc90ed)]:
        offset=file_offset(loads,a,b-a);raw=data[offset:offset+b-a];path=build/(name+'.bin');path.write_bytes(raw)
        p=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',f'--adjust-vma={a}',str(path)],capture_output=True,check=True,timeout=10)
        text=p.stdout.decode(errors='replace');(OUT/(name+'.txt')).write_text(text)
        parsed={int(m[1],16):''.join(m[2].split()) for m in re.finditer(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)',text,re.M)}
        for i in md.disasm(raw,a):assert parsed[i.address]==i.bytes.hex()
        windows.append(dict(name=name,start=a,end=b,sha256=sha256(path),capstone_objdump_agree=True))
    r=json.loads((ROOT/'evidence/globe700-sony-msr/execution/report.json').read_text())
    watched={0xffffffff80bc9bf7,0xffffffff80bc9e65,0xffffffff80bc741e,0xffffffff80bcded3,
             0xffffffff80bc9fde,0xffffffff808c47f0,0xffffffff808c47f7,0xffffffff808c47fe,
             0xffffffff808c4839,0xffffffff80bca010,0xffffffff80aa3550,0xffffffff80aa3615}
    observed=[dict(event=n,instruction=row(s['rip']),before=s['before'],after=s['after'],reads=s['reads'])
              for n,s in enumerate(r['steps']) if s['rip'] in watched]
    assert not any(s['rip'] in (0xffffffff80bca010,0xffffffff80aa3550,0xffffffff80aa3615) for s in r['steps'])
    assert instruction(0xffffffff80bc9fde).op_str=='0xffffffff808c47f0'
    assert instruction(0xffffffff80bca010).op_str=='0xffffffff80aa3480'
    # Validate each scalar field against its original MOV and destination.
    fields=json.loads((OUT/'mpbs-fields.json').read_text())['values']
    field_agreements=[]
    for field in fields:
        i=instruction(field['consumer_rip'])
        if i.mnemonic in ('call','jmp'):continue
        memory=[o for o in i.operands if o.type==X86_OP_MEM]
        assert memory and memory[0].size==field['size']
        if field.get('destination'):
            # Most writes immediately follow the load; three tail fields have
            # an intervening register/store. Locate a matching original store
            # in a bounded 32-byte window instead of inventing adjacency.
            off=file_offset(loads,i.address+i.size,32)
            targets=[]
            for nxt in md.disasm(data[off:off+32],i.address+i.size):
                if nxt.operands and nxt.operands[0].type==X86_OP_MEM and nxt.operands[0].mem.base==X86_REG_RIP:
                    targets.append((nxt.address+nxt.size+nxt.operands[0].mem.disp)&MASK)
            assert field['destination'] in targets,(hex(i.address),hex(field['destination']),targets)
        field_agreements.append(dict(offset=field['offset'],size=field['size'],instruction=row(i.address)))
    setter=instruction(0xffffffff808c4514)
    destination=(setter.address+setter.size+setter.operands[0].mem.disp)&MASK
    assert destination==0xffffffff841bee84
    flag=0xffffffff81937064;flag_offset=file_offset(loads,flag,1)
    flag_segment=next(s for s in loads if s['vaddr']<=flag<s['vaddr']+s['filesz'])
    assert data[flag_offset]==0 and flag_segment['permissions']=='R--'
    assert instruction(0xffffffff808c44ca).operands[1].imm==0x800
    assert instruction(0xffffffff808c44c0).operands[1].imm&MASK==0xffff80000009b744
    # Search only existing top-level raw artifacts, not protected payloads
    # recursively unpacked/decrypted, with duplicate copies skipped by hash.
    sources=[KERNEL,KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin',KERNEL.parent/'nandgroup0.bin',KERNEL.parent/'nandgroup1.bin',
        ROOT/'research/kernel-1360/kernel-13.60-live.bin']
    search=[]
    for path in sources:
        raw=path.read_bytes();hits=[];start=0
        while True:
            offset=raw.find(b'MPBS',start)
            if offset<0:break
            hits.append(dict(file_offset=offset,preceding_hex=raw[max(0,offset-8):offset].hex(),
                following_hex=raw[offset+4:offset+20].hex(),is_original_boot_block_verified=False));start=offset+1
        search.append(dict(path=str(path.relative_to(ROOT)),bytes=len(raw),sha256=sha256(path),markers=hits))
    write_json(OUT/'raw-artifact-search.json',dict(sources=search,original_mpbs_block_recovered=False,
        scope='Literal byte search in existing raw artifacts; encrypted/compressed absence is not content absence; a kernel immediate is not a structure.'))
    new=dict(schema='globe700-mpbs-ordering-and-fields-v1',kernel_sha256=EXPECTED,windows=windows,
        new_rea_function_addresses=[0xffffffff808c44b0,0xffffffff807b6d00,0xffffffff80c870d0],
        known_mpbs_data_copier=dict(entry=0xffffffff808c44b0,source_offset=0x744,bytes=0x800,
            arguments='Incoming RDI is destination; RSI is assembled from literal and current direct-map index globals; EDX=0x800.',
            tailcall=0xffffffff808c44de,copy_function=0xffffffff80494200,copy_end_offset=0xf44),
        mutable_cached_field=dict(initial_source_offset=0x6e0,initial_consumer=0xffffffff808c4881,
            cached_global=destination,setter_entry=0xffffffff808c4510,setter_instruction=row(setter.address),
            conclusion='Kdata cache is not by itself a pre-entry MPBS checkpoint; this original setter can change one copied value.'),
        fixed_layout=dict(signature_offset=4,signature_ascii='MPBS',minimum_known_extent=0x115c,
            header_length_version_checksum_not_recovered=True,original_owner_not_recovered=True,
            validated_scalar_consumers=field_agreements,
            co_location_evidence='Opaque copy ends at +0xf44; copied 3-byte field at +0xf44, dword at +0xf48 and old bootstrap scalars at +0xf4c/+0xf54 form a coherent fixed-offset usage pattern. No common producer is thereby authenticated.'),
        index_globals=dict(pml4=0xffffffff84418be4,pdpt=0xffffffff84418be8,
            deterministic_branch=dict(condition='return(807b6d00)!=0 AND return(80c870d0, RDI=0xc)!=0',
                instructions=[row(a) for a in (0xffffffff80aa352f,0xffffffff80aa3534,0xffffffff80aa3536,
                0xffffffff80aa3538,0xffffffff80aa353d,0xffffffff80aa3542,0xffffffff80aa3544,0xffffffff80aa3550,0xffffffff80aa355a)],values=[510,0]),
            first_condition=dict(flag_address=flag,flag_mask=4,original_byte=0,permissions='R--',
                flag_test=row(0xffffffff807b6d27),early_zero_branch=row(0xffffffff807b6d2e),
                return_zero_instruction=row(0xffffffff807b6d50),
                conditional_buffer=0xffffffff81937088,buffer_bytes=16,buffer_bit_mask=4,
                interpretation='For the unchanged input and admitted immutable RO mapping this helper returns zero, so the later pmap takes the generated-index path; 510/0 cannot simply be substituted.'),
            alternative_branch=dict(first_index='u8 generated byte | 0x100, reject 0x1ff and value equal to global 8441779c',
                second_index='((u8 second_byte*2) XOR u8 first_byte) & 0x1fc; reject >0x1dc or equal to 844a6b80',
                stores=[row(0xffffffff80aa3615),row(0xffffffff80aa365d)],
                generator_call=0xffffffff80d849d0,original_randomness_semantics_not_authenticated=True),
            initial_zero_state='Measured BSS zero before the later native producer; no evidence that an original producer was skipped by an earlier synthetic branch.'),
        original_order=dict(observed_events=observed,
            unconditional_calls=[row(a) for a in (0xffffffff80bc9fde,0xffffffff80bc9fe3,0xffffffff80bca004,0xffffffff80bca010)],
            efi_callback=0xffffffff80bc9e65,efi_conversion=0xffffffff80bc741e,insertion=0xffffffff80bcded3,
            follows_efi_but_precedes_pmap=True,sysinit_cannot_be_used_to_supply_this_pre_main_dependency=True,
            physically_eligible_vm_pages_do_not_supply_mpbs_contents=True),
        effective_address=dict(expression='FFFF80000009B6C4 OR (u32[84418BE4]<<39) OR (s32[84418BE8]<<30)',
            register='rax',observed_value=0xffff80000009b6c4,
            trace=[dict(event=n,instruction=row(s['rip']),before=s['before'],after=s['after'],reads=s['reads'])
                for n,s in enumerate(r['steps']) if 0xffffffff808c47f0<=s['rip']<0xffffffff808c483f]),
        original_preentry_requirement=dict(required_for_consumer='Readable high alias of coherent boot data before native pmap reselects the map',
            address_and_permission_contract_fully_recovered=False,physical_9b000_identity_in_original_sony_not_proven=True),
        later_pmap_leaf_evidence=dict(instructions=[row(a) for a in (0xffffffff80aa413b,0xffffffff80aa4140,
            0xffffffff80aa4167,0xffffffff80aa4171,0xffffffff80aa41a2,0xffffffff80aa41a6)],
            scope='Conditional 1 GiB leaf sequence starts from flags 0x1e3 and increments the physical leaf by 1 GiB; alternate lower-level tables also exist. This is later static construction, not an installed early translation.'),
        runtime_fix_justified=False,new_sony_execution=False)
    write_json(OUT/'mpbs-contract.json',new)
    print(json.dumps(dict(scalar_consumers_checked=len(field_agreements),opaque_copy_bytes=0x800,
        mutable_cache_global=hex(destination),raw_marker_counts=[len(x['markers']) for x in search],
        original_mpbs_recovered=False,skipped_native_producer_evidence=False)))


if __name__=='__main__':main()
