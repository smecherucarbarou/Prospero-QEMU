"""Offline backward slice of the first unexplained MPBS boot-parameter read.

Uses original ELF bytes, independently replayed RSP events and Ghidra Listing
measurements. Does not infer physical addresses from a virtual-address suffix.
"""
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,walk,TABLES
from ps5lab.globe_handoff_probe import decoder
from ps5lab.harness import ROOT,sha256,write_json,tool

OUT=ROOT/'evidence/globe700-rea'
RX_ENTRY=0xffffffff808c47f0
FRONTIER=0xffffffff808c483f
GLOBALS=(0xffffffff84418be4,0xffffffff84418be8)
MASK=(1<<64)-1


def main():
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    from capstone.x86 import X86_OP_IMM,X86_OP_MEM,X86_REG_RIP
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1]
    data=KERNEL.read_bytes();md=decoder()
    def at(rip):
        offset=file_offset(loads,rip,15)
        return next(md.disasm(data[offset:offset+15],rip,count=1))
    def row(i):
        return dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str)
    capture=ROOT/'evidence/globe700-sony-msr/execution'
    r=json.loads((capture/'report.json').read_text());run=Path(r['run_dir'])
    proof=json.loads((capture.parent/'independent-execution.json').read_text())
    assert proof['experimental_total_retired']==17280 and proof['original_rx_snapshots_unchanged']
    assert r['dependency']['rip']==FRONTIER
    final=r['final_registers'];assert final['cr3']==TABLES==0x200000
    steps={s['rip']:s for s in r['steps'] if RX_ENTRY<=s['rip']<FRONTIER}
    a=steps[0xffffffff808c47fe]['reads'][0];b=steps[0xffffffff808c47f7]['reads'][0]
    assert (a['address'],b['address'])==GLOBALS
    pml4=struct.unpack('<I',bytes.fromhex(a['bytes_hex']))[0]
    pdpt=struct.unpack('<i',bytes.fromhex(b['bytes_hex']))[0]
    component=((pml4<<39)|((pdpt<<30)&MASK))&MASK
    computed=component|0xffff80000009b6c4
    assert computed==final['rax']==r['dependency']['address'] and pml4==pdpt==0
    bss=[]
    for va in GLOBALS:
        s=next(s for s in loads if s['vaddr']<=va<s['vaddr']+s['memsz'])
        assert va>=s['vaddr']+s['filesz']
        observed_writes=[dict(step=n,**w,rip=x['rip']) for n,x in enumerate(r['steps']) for w in x['writes_after']
                         if w['address']<va+4 and va<w['address']+len(bytes.fromhex(w['bytes_hex']))]
        assert observed_writes==[]
        bss.append(dict(address=va,source='original declared BSS in fresh QEMU RAM; no segment file bytes supplied here; zero measured in raw RSP before the read',
                        source_segment=s['index'],observed_value=0,observed_writes=observed_writes))
    # Full RX scan is bounded to the existing original executable PT_LOAD.
    scan=Cs(CS_ARCH_X86,CS_MODE_64);scan.skipdata=True
    targets={*GLOBALS,RX_ENTRY,0xffffffff808c4a90,0xffffffff841bee70}
    references=[]
    for s in loads:
        if not s['flags']&1:continue
        for address,size,mnemonic,operands in scan.disasm_lite(data[s['offset']:s['offset']+s['filesz']],s['vaddr']):
            match=re.search(r'\[rip ([+-]) (0x[0-9a-f]+)\]',operands)
            target=(address+size+(1 if match[1]=='+' else -1)*int(match[2],16))&MASK if match else None
            direct=mnemonic in ('call','jmp') and operands in {hex(t) for t in targets}
            if target in targets or direct:
                references.append(dict(rip=address,mnemonic=mnemonic,operands=operands,
                                       target=int(operands,16) if direct else target))
    write_json(OUT/'static-target-references.json',references)
    writers=[x for x in references if x['target'] in GLOBALS and x['operands'].startswith('dword ptr [')]
    assert {x['rip'] for x in writers}=={0xffffffff80aa3550,0xffffffff80aa355a,0xffffffff80aa3615,0xffffffff80aa365d}
    incoming=[x for x in references if x['target']==RX_ENTRY and x['mnemonic']=='call']
    assert [x['rip'] for x in incoming]==[0xffffffff80bc9fde]
    assert at(0xffffffff80bca010).op_str=='0xffffffff80aa3480'
    assert not any(s['rip']==0xffffffff80bca010 for s in r['steps'])
    observed=(capture/'observed-tables.bin').read_bytes()
    initial=(run/'tables.bin').read_bytes()
    translations=[]
    for va in (computed,0x9b6c4,0x9bf4c,0x9bf54,0x9b6f4):
        translations.append(dict(virtual=va,initial=walk(initial,va),observed=walk(observed,va)))
    assert not translations[0]['observed']['present']
    assert translations[1]['observed']['physical']==0x9b6c4
    assert ((computed>>39)&511)==256
    assert translations[0]['observed']['steps'][0]==dict(level=39,entry=0)
    # The unknown high alias is absent even though the separately owned low
    # scalar page exists. Presence of RAM and a numeric offset gives no content.
    low=r['low_page_final']
    if isinstance(low,dict):
        assert sha256(Path(low['path']))==low['sha256']
        low=Path(low['path']).read_bytes()
    else:low=bytes.fromhex(low)
    assert len(low)==4096
    new_range=low[0x6c4:0x6cc]
    reads=[]
    window=[]
    offset=file_offset(loads,RX_ENTRY,0x29f)
    function=list(md.disasm(data[offset:offset+0x29f],RX_ENTRY))
    for i in function:
        window.append(row(i))
        if i.mnemonic=='movabs' and any(o.type==X86_OP_IMM and
                (o.imm&MASK)&0xffffffffffff0000==0xffff800000090000 for o in i.operands):
            reads.append(row(i))
    write_json(OUT/'frontier-original-disassembly.json',window)
    signature=at(0xffffffff808c4ab9)
    assert signature.operands[1].imm==0x5342504d
    # Independent GNU opcode and boundary comparison for the complete frontier.
    build=ROOT/'build/globe-rea';binary=build/'frontier-original.bin'
    binary.write_bytes(data[offset:offset+0x29f])
    objdump=tool('objdump',[])
    p=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',
                      f'--adjust-vma={RX_ENTRY}',str(binary)],capture_output=True,check=True,timeout=20)
    listing=p.stdout.decode(errors='replace');(OUT/'frontier-objdump.txt').write_text(listing)
    parsed={int(m[1],16):''.join(m[2].split()) for m in re.finditer(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)',listing,re.M)}
    assert all(parsed[i.address]==i.bytes.hex() for i in function)
    # REA and Ghidra Listing instruction bodies versus original opcode bytes,
    # direct branch/call destinations and RIP-relative data references.
    gh=json.loads((OUT/'ghidra-instructions.json').read_text())
    assert gh['program_sha256']==json.loads((OUT/'representation.json').read_text())['derived_sha256']
    comparisons=[]
    for name,entry in [('cpu',0xffffffff80a19c30),('efi',0xffffffff80bcde40),('frontier',RX_ENTRY)]:
        dossier=json.loads((OUT/(name+'-function.json')).read_text())
        nr=dossier['normalized_result'];g=next(x for x in gh['targeted_functions'] if int(x['entry'],16)==entry)
        measurements={int(x['rip'],16):x for x in g['instructions']}
        selected=[int(x.split(': ',1)[0],16) for x in nr['assembly']]
        assert set(selected)==set(measurements)
        direct=0;datarefs=0;missing_refs=[]
        for address,measurement in measurements.items():
            i=at(address);assert i.bytes.hex()==measurement['bytes_hex']
            if (i.mnemonic.startswith('j') or i.mnemonic=='call') and i.operands[0].type==X86_OP_IMM:
                assert hex(i.operands[0].imm&MASK)[2:] in measurement['flows'];direct+=1
            for operand in i.operands:
                if operand.type==X86_OP_MEM and operand.mem.base==X86_REG_RIP:
                    target=(i.address+i.size+operand.mem.disp)&MASK
                    if not any(int(x['to'],16)==target for x in measurement['references']):
                        rendered=re.findall(r'\[(-?0x[0-9a-f]+)\]',measurement['assembly'],re.I)
                        assert any((int(value,16)&MASK)==target for value in rendered), (name,hex(address),hex(target),measurement)
                        missing_refs.append(dict(rip=address,target=target,
                            reason='Listing operand agrees; Ghidra reference manager did not materialize this edge in targeted no-autoanalysis project'))
                    datarefs+=1
        observed={x['rip'] for x in r['steps'] if x['rip'] in measurements}
        comparisons.append(dict(function=name,entry=entry,body=nr['procedure']['body'],
            rea_evidence_id=dossier['evidence_id'],instructions=len(measurements),
            direct_branches_and_calls=direct,rip_data_references=datarefs,
            observed_runtime_rips=len(observed),all_opcode_bytes_and_boundaries_match=True,
            all_direct_flows_match=True,all_rip_operand_addresses_match=True,
            all_rip_data_references_materialized=not missing_refs,missing_reference_edges=missing_refs,
            symbol_names='analyst labels; original Sony symbols unavailable',
            pseudocode_available=bool(nr['pseudocode']),
            limitations=nr['limitations'],pseudocode_warnings=re.findall(r'/\* WARNING:.*?\*/',nr['pseudocode'],re.S)))
    write_json(OUT/'rea-acceptance.json',dict(passed=True,functions=comparisons,
        all_original_ptload_bytes_attested=gh['verified_loads'],
        original_direct_auto_analysis_completed=False,
        selected_representation_only=True,whole_program_coverage_claimed=False,
        important_disagreement='Ghidra pseudocode can remove blocks or infer types; raw opcode/Listing and RSP remain authoritative. Existing-project caller/callee coverage is partial.'))
    kdpath=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin';kd=kdpath.read_bytes()
    # The earlier independent RO-anchor study established a -4096 adjustment
    # for the late portion. Still label cached runtime values as candidates,
    # never as the pre-entry firmware block or as a physical mapping contract.
    kdrows=[]
    for address,size in [(GLOBALS[0],4),(GLOBALS[1],4),(0xffffffff841bee70,12),
                         (0xffffffff841beecc,12),(0xffffffff841bee20,64)]:
        kdrows.append(dict(link_address=address,bytes=size,candidates=[dict(adjustment=adj,
            offset=address-0xffffffff80e70000+adj,
            bytes_hex=kd[address-0xffffffff80e70000+adj:address-0xffffffff80e70000+adj+size].hex())
            for adj in (0,-4096)],boot_state_authenticated=False))
    e820=json.loads((capture.parent/'profiles/ram-report.json').read_text())
    containing=[x for x in e820['e820'] if x['base']<=0x9b6c4<x['base']+x['length']]
    chain=[dict(event_number=n,original_instruction=row(at(s['rip'])),reads=s['reads'],
                before={k:s['before'][k] for k in ('rax','rbx','rsp','cr3')},
                after={k:s['after'][k] for k in ('rax','rbx','rsp','cr3')})
           for n,s in enumerate(r['steps']) if RX_ENTRY<=s['rip']<FRONTIER]
    result=dict(schema='globe700-frontier-backward-slice-v1',kernel_sha256=EXPECTED,
        trace_sha256=sha256(capture/'report.json'),retired=17280,frontier=row(at(FRONTIER)),
        enclosing_function=dict(entry=RX_ENTRY,normal_ret=0xffffffff808c4a8e,incoming_direct_calls=incoming,
            arguments='No incoming argument register contributes to the read; globals and immediate constants are used. RDI/RSI/RDX are overwritten for the later 6-byte copy.'),
        address_expression='0xffff80000009b6c4 | (uint64(u32[84418be4]) << 39) | (uint64(s32[84418be8]) << 30)',
        observed_pml4_component=pml4,observed_pdpt_component=pdpt,computed_virtual_address=computed,
        globals=bss,backward_trace=chain,cr3=final['cr3'],page_table_translations=translations,
        native_global_writers=writers,native_global_writer_function=0xffffffff80aa3480,
        writer_callsite=0xffffffff80bca010,writer_executed=False,
        early_copy_callsite=0xffffffff80bc9fde,early_copy_precedes_native_pmap=True,
        expected_low_block=dict(low_literal_page=0x9b000,canonical_literal_page=0xffff80000009b000,
            signature_check_function=0xffffffff808c4a90,signature_instruction=row(signature),
            signature_ascii='MPBS',signature_offset=4,additional_read_offset=0x1154,
            neighboring_function_executes=False,semantic_field_names_unknown=True,
            original_producer_unknown=True,known_low_literal_producers=reads),
        relationship_to_prior_scalars='Same explicit low 4 KiB literal page in original accesses; old scalar slots are read absolutely and cleared. This proves common address-page usage, not authoritative structure layout or firmware contents.',
        physical_address=dict(actual_translation=None,low_offset_candidate=0x9b6c4,
            reason='High canonical PML4[256] absent in both initial and observed tables; the suffix is not an actual walk result.',
            separate_identity_mapping=0x9b6c4,e820_contains_candidate=containing,
            reservation='Low 1 MiB reserved; explicit lab ownership admits only 3 qwords on 0x9b000.',
            current_low_qword_hex=new_range.hex(),contents_authenticated=False),
        kdata=dict(sha256=sha256(kdpath),contains_complete_mpbs_magic=False if kd.find(b'MPBS')<0 else True,
                   cached_runtime_candidates=kdrows,cold_boot_replay_authorized_by_evidence=False),
        hypotheses=[
            dict(id='A',result='A high alias mapping is genuinely absent, but installing it is insufficient without ownership and contents.'),
            dict(id='B',result='Original code expects a boot-parameter block; no intact MPBS block or original producer recovered.'),
            dict(id='C',result='Loader has no general direct map. Native randomized direct-map construction is later; no native corrupt mapping observed.'),
            dict(id='D',result='No physical_delta conversion feeds this read. It is direct immediate OR index arithmetic, not the earlier kernel/PA affine conversion.'),
            dict(id='E',result='No incoming synthetic PFN or earlier scalar feeds the effective address. Loader handoff is incomplete for this boot-block contract.'),
            dict(id='F',result='Pmap writes the index globals later. Original code calls this field-copy routine first; waiting for pmap cannot satisfy the early read.'),
        ],
        minimum_missing=['Pre-entry MPBS block bytes and version/layout or a verified original producer.',
                         'Loader page-table/DMAP contract mapping that block before pmap, including actual PA and ownership.',
                         'Coherent platform configuration for the copied fields; runtime cache values alone are insufficient.'],
        runtime_memory_fix_justified=False,sony_opcodes_changed=False,new_sony_execution=False,
        native_main_returned=False,sony_userspace=False)
    write_json(OUT/'frontier-dataflow.json',result)
    print(json.dumps(dict(frontier=hex(FRONTIER),virtual=hex(computed),
        read_register='rax',source_global_values=[pml4,pdpt],physical_translation=None,
        direct_callers=len(incoming),native_pmap_writers=len(writers),
        rea_functions_crosschecked=len(comparisons),correction_justified=False)))


if __name__=='__main__':main()
