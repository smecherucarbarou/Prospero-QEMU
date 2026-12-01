"""Compare partial current-entry captures, original requirements, upstream gaps."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.entry_evidence import compare_entry_models
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_handoff_probe import decoder

OUT=ROOT/'evidence/globe700-entry-research'


def integrated(out):
    r=json.loads((ROOT/'evidence/globe700-sony-msr/execution/report.json').read_text())
    previous=json.loads((ROOT/'evidence/globe700-boot-contract/comparison.json').read_text())
    assert sha256(KERNEL)==EXPECTED
    c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1];raw=KERNEL.read_bytes()
    entry=c['entry'];offset=file_offset(loads,entry,64)
    instructions=[dict(rip=i.address,bytes_hex=i.bytes.hex(),assembly=i.mnemonic+' '+i.op_str)
        for i in decoder().disasm(raw[offset:offset+64],entry)]
    current=[];original=[];requirements=[];fields=[]
    capture_ref='evidence/globe700-sony-msr/execution/report.json'
    def record(field,width,value,classification,source,phase='entry',known_mask=None,evidence=None):
        return dict(field=field,width=width,value=value,known_mask=((1<<width)-1 if value is not None else 0) if known_mask is None else known_mask,
            classification=classification,source=source,phase=phase,evidence=evidence or [capture_ref])
    for name in ['rip','rsp','rdi','rsi','rbp','eflags','cs','ss','ds','es','fs','gs',
                 'fs_base','gs_base','k_gs_base','cr0','cr3','cr4','efer',
                 'gdt_base','gdt_limit','idt_base','idt_limit']:
        width=16 if name in ('cs','ss','ds','es','fs','gs','gdt_limit','idt_limit') else 32 if name=='eflags' else 64
        value=r['entry_registers'].get(name)
        current.append(record(name,width,value,'synthetic_loader' if value is not None else 'unknown','preserved entry capture'))
        original.append(record(name,width,None,'unknown','no pre-entry CPU checkpoint',evidence=['boot-candidates.json']))
        requirements.append(dict(id='original_exact_'+name,field=name,width=width,required_mask=None,expected=None,
            phase='entry',classification='static_inference',evidence=['No authenticated exact original entry value recovered'],
            confidence='unknown; current laboratory values do not define a native requirement'))
        fields.append(dict(name=name,current_value=value,current_classification='synthetic_loader' if value is not None else 'unknown',
            original_initial_value=None,original_classification='unknown',confidence='Original exact initial value unavailable',
            evidence=[capture_ref,'boot-candidates.json']))
    for name,mask in [('cr0',1<<31),('cr4',1<<5),('efer',1<<10)]:
        requirements.append(dict(id='generic_long_mode_'+name,field=name,width=64,required_mask=mask,expected=mask,
            phase='entry',classification='static_inference',evidence=['Original 64-bit entry instructions','AMD64 APM vol2 chapter5'],
            confidence='Generic long-mode requirement, not exact proprietary CPU state'))
    for name in ('entry_instruction_executable','entry_stack_arguments_readable','bootstrap_scalars_writable','mpbs_first_read_mapped'):
        old=next(x for x in previous['requirements'] if x['id']==name)
        phase=old['phase'];fact=old['supplied']
        assert fact['known'] and type(fact['value']) is bool
        current.append(record(name,1,int(fact['value']),'synthetic_loader','verified page-walk comparison',phase=phase,
            evidence=['evidence/globe700-boot-contract/comparison.json']))
        original.append(record(name,1,None,'unknown','missing original pre-entry tables',phase=phase,evidence=['boot-candidates.json']))
        requirements.append(dict(id=name,field=name,width=1,required_mask=1,expected=1,phase=phase,
            classification='original_code',evidence=old['requirement_evidence'],confidence='Demonstrated consumer precondition'))
    contract=dict(schema='original-globe-entry-contract-v2',kernel_sha256=EXPECTED,link_entry=entry,
        actual_original_entry_rip_and_bias_unknown=True,cpu_fields=fields,original_entry_instructions=instructions,
        stack_abi=dict(classification='original_code',layout=[
            dict(offset=0,size=4,meaning='unused 32-bit return word'),
            dict(offset=4,size=4,meaning='module metadata PFN, 4 KiB units'),
            dict(offset=8,size=4,meaning='free physical end PFN, 4 KiB units')],
            module_pointer_conversion='Native helper converts PFN to physical then kernel virtual address',
            initial_rdi_rsi_values_are_not_stack_arguments=True,
            evidence=['evidence/globe700-handoff/','evidence/globe700-preload/validation.json',
                'docs/GLOBE_700_GUEST_PRELOAD.md']),
        memory=dict(early_cr3_and_tables='unknown',mpbs_initial_backing='unknown',mpbs_initial_contents='unknown',
            minimum_observed_mpbs_extent=0x115c,entire_extent_pre_pmap=False,initial_memory_owner='unknown',
            original_efi_preload='Recovered runtime metadata; not an entry checkpoint or lab RAM map',
            later_runtime_root_is_not_entry_root=True,external_relocation_destinations_unowned=14970),
        cpu_features=dict(current_profile='evidence/globe700-sony-msr/profiles/cpuid-hypervisor-profile.json',
            current_maxphyaddr=40,classification='synthetic_hardware',
            original_exact_cpuid_and_firmware_state='unknown',
            private_msr_profile='Existing opt-in experiment; native Sony semantics unknown; strict baseline preserved'),
        ordering=[dict(object='MPBS initial source and early high mapping',producer='unknown pre-entry environment',phase='required pre_pmap',confidence='Consumer requirement only'),
            dict(object='CPU/cache/EFI/SMAP setup',producer='Original kernel before frontier',phase='pre_pmap',confidence='Prior experimental native execution'),
            dict(object='DMAP indices and native pmap root',producer='Original later pmap',phase='post_pmap',confidence='Original code and runtime candidate'),
            dict(object='SYSINIT selection and callback order',producer='Original dispatcher after main returns',phase='post_main',confidence='Offline plan only; writable ranges recapture required')],
        upstream_evidence='boot-candidates.json',original_preentry_handoff_recovered=False,
        evidence_classifications=['original_code','original_artifact','static_inference','synthetic_loader','synthetic_hardware','unknown'])
    write_json(out/'entry-contract.json',contract)
    models={'A_current_synthetic_entry':current,'C_original_preentry_artifacts':original}
    write_json(out/'entry-requirements.json',requirements);write_json(out/'entry-models.json',models)
    return requirements,models


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--requirements',type=Path);p.add_argument('--models',type=Path)
    p.add_argument('--output',type=Path,default=OUT);args=p.parse_args()
    if bool(args.requirements)!=bool(args.models):p.error('Supply both custom inputs')
    args.output.mkdir(parents=True,exist_ok=True)
    requirements,models=(json.loads(args.requirements.read_text()),json.loads(args.models.read_text())) if args.requirements else integrated(args.output)
    result=compare_entry_models(requirements,models);write_json(args.output/'entry-comparison.json',result)
    lines=['# Entry-state models','',
        'B: original-code requirements; A: measured synthetic entry; C: existing pre-entry artifacts.',
        'Unknown exact original register values are not ABI bugs. Partial captures retain unknown bits.','',
        '| Model | Matched | Mismatch | Unknown requirement | Unknown capture | Source conflict |','|---|---|---|---|---|---|']
    for name,counts in result['counts'].items():lines.append('| '+name+' | '+' | '.join(str(v) for v in counts.values())+' |')
    lines+=['','Known mismatch: MPBS read FFFFFFFF808C483F has no demonstrated early translation.',
        'No new pre-entry evidence establishes an authentic repair. Runtime pmap is excluded as entry state.',
        'Independent downstream deliverable: initial SYSINIT membership/filter/order plan, conditional on captured writable range globals.']
    (args.output/'entry-comparison.md').write_text('\n'.join(lines)+'\n')
    print(json.dumps(result['counts'],sort_keys=True))


if __name__=='__main__':main()
