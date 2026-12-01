"""Offline boot-contract comparison and phase-labelled MPBS schema.

Default: compare the preserved experiment with original-code requirements.
Custom inputs: --requirements FILE --observations FILE --output DIRECTORY.
No builder, emulator, instruction patch, or guest-memory write is performed.
"""
import argparse
import gzip
import json
from pathlib import Path
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.boot_contract import compare_contract
from ps5lab.early_paging import PhysicalCapture,walk_range

OUT=ROOT/'evidence/globe700-boot-contract'
CAPTURE=ROOT/'evidence/globe700-sony-msr/execution'


def load(path):
    return json.loads(path.read_bytes() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes()))


def source(path,needle):
    lines=(ROOT/path).read_text().splitlines()
    return dict(path=path,line=next(n for n,line in enumerate(lines,1) if needle in line),text=needle)


def mpbs_schema(out):
    old=load(ROOT/'evidence/globe700-mpbs/mpbs-fields.json')
    fields=[]
    for r in old['values']+old['missing']:
        offset=r['offset'];size=r['size'];rip=r['consumer_rip']
        early=0xffffffff808c483f<=rip<=0xffffffff808c4a76
        copy=offset in (0x310,0x318,0x350,0xf44,0x744)
        row=dict(offset=offset,size=size,reader_or_copier_rip=rip,
            access_width='bulk copy; implementation-dependent chunks' if copy else size,
            likely_type='opaque bytes' if size>8 or size in (3,6) else 'integer/bitfield; meaning unknown',
            cache_destination=r.get('destination'),classification='original_code',
            evidence=['evidence/globe700-mpbs/mpbs-contract.json','evidence/globe700-mpbs/mpbs-fields.json'],
            read_before_later_native_pmap=early if early else None,
            required_before_pmap=early if early else None,
            access_condition='Requirement applies when this original control-flow path accesses the field; later branches have not executed',
            read_before_original_provisioning=None,initial_value_known=False,initial_value=None,
            native_source_writer_found=False,producer='unknown',
            confidence='Exact offset/extent; semantic meaning and original contents unknown')
        if offset==4:row.update(likely_type='4-byte signature compared with MPBS',expected_comparison_hex='4d504253',
            caveat='A comparison constant is not recovered original structure contents; caller phase unresolved')
        if offset==0x744:row.update(likely_type='opaque 0x800-byte copy to caller RDI',
            meaning='No demonstrated CPU/platform/hypervisor/diagnostic type',
            caveat='Pre-pmap caller lifetime unresolved; copy ends at +0xf44')
        if offset==0x6e0:row['cache_mutation']=dict(writer_rip=0xffffffff808c4514,
            source='RDI argument; not a writer to original MPBS',evidence='evidence/globe700-mpbs/mutable-cache-rea.json')
        fields.append(row)
    scalar=load(ROOT/'evidence/globe700-mpbs/mpbs-contract.json')
    for offset,reader,writer in ((0xf4c,0xffffffff80bc908e,0xffffffff80bc90bb),
                                 (0xf54,0xffffffff80bc90ac,0xffffffff80bc90c7),
                                 (0x6f4,0xffffffff80bc90d3,0xffffffff80bc90e2)):
        fields.append(dict(offset=offset,size=8,access_width=8,likely_type='bootstrap scalar; native read then clear',
            classification='original_code',evidence=['evidence/globe700-mpbs/bootstrap-scalars.txt'],
            instruction_window=[0xffffffff80bc908e,0xffffffff80bc90ed],
            reader_rip=reader,writer_rip=writer,
            initial_value_known=False,initial_value=None,native_source_writer_found=True,
            native_writer_kind='clear after read, not original provisioning',producer='unknown',
            required_before_pmap=True,read_before_later_native_pmap=True,read_before_original_provisioning=None,
            experiment='Laboratory scalar values only; no original MPBS provenance'))
    result=dict(schema='partial-original-mpbs-schema-v1',fields=sorted(fields,key=lambda x:(x['offset'],x['size'])),
        minimum_observed_extent=0x115c,complete_size_known=False,version_length_checksum_unknown=True,
        first_consumer_pre_pmap_known_extent=0xf7c,
        all_known_fields_required_pre_pmap=False,original_producer_found=False,
        initial_contents_known=False,original_memory_owner='unknown',
        laboratory_zero_bytes_are_original_values=False,
        runtime_cache_is_not_initial_state=True,
        opaque_copy_evidence=scalar['known_mpbs_data_copier'])
    write_json(out/'mpbs-schema.json',result)
    return result


def integrated(out):
    report=load(CAPTURE/'report.json');paging=load(ROOT/'evidence/globe700-mpbs/paging-validation.json')
    runtime=load(OUT/'original-pmap.json');schema=mpbs_schema(out)
    before=report['entry_registers'];stop=report['final_registers']
    tables=CAPTURE/'observed-tables.bin'
    assert sha256(tables)==paging['source_hashes'][str(tables.relative_to(ROOT))]
    memory=PhysicalCapture([(stop['cr3'],tables.read_bytes())])
    target=walk_range(memory.read,0xffff80000009b6c4,8,stop,40)
    assert target==paging['actual_walk'] and not target['allowed']
    stack=walk_range(memory.read,before['rsp'],12,before,40)
    code=walk_range(memory.read,before['rip'],1,before,40,access='execute')
    low=walk_range(memory.read,0x9bf4c,16,stop,40,access='write')
    assert stack['allowed'] and code['allowed'] and low['allowed']
    requirements=[];observations={}
    def add(name,expected,value,phase,evidence,*,operation='equals',known=True,
            classification='original_code',scope='execution_precondition',supplied_class='synthetic_loader'):
        requirements.append(dict(id=name,observation=name,expected=expected,phase=phase,operation=operation,
            classification=classification,scope=scope,evidence=evidence))
        observations[name]=dict(value=value,phase=phase,known=known,classification=supplied_class if known else 'unknown',
            evidence=['evidence/globe700-sony-msr/execution/report.json','evidence/globe700-mpbs/paging-validation.json'])
    entry_evidence=['Original ELF entry FFFFFFFF80450280 executes in 64-bit mode',
        'evidence/globe700-sony-msr/independent-execution.json',
        'AMD APM vol.2 revision3.39 chapter5; research/globe700-msr/amd-apm-vol2-2022.txt']
    add('entry_paging_enabled',1<<31,before['cr0'],'entry',entry_evidence,operation='mask_contains',classification='static_inference')
    add('entry_pae_enabled',1<<5,before['cr4'],'entry',entry_evidence,operation='mask_contains',classification='static_inference')
    add('entry_long_mode_active',1<<10,before['efer'],'entry',entry_evidence,operation='mask_contains',classification='static_inference')
    add('entry_instruction_executable',True,code['allowed'],'entry',entry_evidence)
    add('entry_stack_arguments_readable',True,stack['allowed'],'entry',entry_evidence)
    add('bootstrap_scalars_writable',True,low['allowed'],'pre_pmap',['Original read/clear window FFFFFFFF80BC908E..80BC90ED','evidence/globe700-mpbs/bootstrap-scalars.txt'])
    add('mpbs_first_read_mapped',True,target['allowed'],'pre_pmap',[
        'Original instruction FFFFFFFF808C483F: 488b00, 8-byte read via RAX',
        'evidence/globe700-mpbs/mpbs-contract.json',
        source('ps5lab/globe_entry_probe.py','def make_tables'),
        source('ps5lab/globe_handoff.py','def add_low_mapping'),
        source('ps5lab/globe_preload.py','def map_ranges')])
    # These obligations gate an evidence-supported correction. They do not
    # claim that the native ABI contains fields expressing our knowledge.
    for name,evidence in [
        ('original_preentry_producer_established','evidence/globe700-boot-contract/producer-search.json'),
        ('initial_mpbs_contents_sourced','evidence/globe700-boot-contract/original-pmap.json'),
        ('initial_memory_owner_established','evidence/globe700-boot-contract/artifact-inventory.json.gz'),
        ('original_entry_cr3_and_tables_recovered','evidence/globe700-boot-contract/original-pmap.json'),
        ('external_relocation_ownership_established','evidence/globe700-boot-prerequisites/kdata-page-correspondence.json.gz')]:
        add(name,True,None,'entry',[evidence],known=False,scope='evidence_obligation',classification='static_inference')
    graph=dict(schema='boot-producer-consumer-graph-v1',nodes=[
        dict(id='firmware',label='Existing opaque boot/security components',classification='original_artifact',phase='unknown',evidence=['artifact-inventory.json.gz']),
        dict(id='producer',label='Original pre-entry producer',classification='unknown',phase='entry',evidence=['producer-search.json']),
        dict(id='early',label='Early CR3, MPBS contents and ownership',classification='unknown',phase='entry',evidence=['comparison.json']),
        dict(id='entry',label='Original entry FFFFFFFF80450280',classification='original_code',phase='entry',evidence=entry_evidence),
        dict(id='efi',label='Native EFI conversion/SMAP returned',classification='original_code',phase='pre_pmap',evidence=['../globe700-sony-msr/independent-execution.json']),
        dict(id='consumer',label='MPBS FFFFFFFF808C483F unretired',classification='original_code',phase='pre_pmap',evidence=['../globe700-mpbs/mpbs-contract.json']),
        dict(id='pmap',label='Later native pmap FFFFFFFF80AA3480 / CR3 sink 80AA44AC',classification='original_code',phase='post_pmap',evidence=['root-writer-rea.json','cr3-consumer-rea.json']),
        dict(id='runtime',label='Kdata runtime root candidate PA18351000 / indices467,56',classification='original_artifact',phase='runtime',evidence=['original-pmap.json']),
        dict(id='lowbytes',label='Original low physical pages 9B000/9C000 unavailable',classification='unknown',phase='unknown',evidence=['original-pmap.json'])],
        edges=[dict(source=a,target=b,relationship=rel,classification=kind,evidence=evidence) for a,b,rel,kind,evidence in [
            ('firmware','producer','Candidate only; no established executable handoff','unknown',['artifact-inventory.json.gz','producer-search.json']),
            ('producer','early','Provisioning required; mechanism unknown','unknown',['comparison.json']),
            ('early','entry','Original handoff context not captured','unknown',['original-pmap.json']),
            ('entry','efi','Observed native execution under experimental environment','original_code',['../globe700-sony-msr/independent-execution.json']),
            ('efi','consumer','Observed unconditional call 80BC9FDE','original_code',['../globe700-mpbs/post-efi-order.txt']),
            ('consumer','pmap','Later call 80BCA010 has not executed','original_code',['../globe700-mpbs/post-efi-order.txt']),
            ('pmap','runtime','Original root writer/sink plus consistent captured bytes; not CPU checkpoint','static_inference',['original-pmap.json','root-writer-rea.json']),
            ('runtime','lowbytes','Runtime translation established; target contents outside capture','original_artifact',['original-pmap.json'])]],
        forbidden_inference=dict(source='runtime',target='early',reason='Later root/global values cannot authenticate entry state; recovered root itself lacks PML4[256]'))
    write_json(out/'dependency-graph.json',graph)
    mermaid=['flowchart LR']
    for n in graph['nodes']:mermaid.append(f'  {n["id"]}["{n["label"]}"]')
    for e in graph['edges']:mermaid.append(f'  {e["source"]} --> {e["target"]}')
    (out/'dependency-graph.mmd').write_text('\n'.join(mermaid)+'\n')
    write_json(out/'requirements.json',requirements);write_json(out/'observations.json',observations)
    write_json(out/'paging-observations.json',dict(entry_code=code,entry_stack=stack,bootstrap_scalars=low,mpbs_first_read=target,
        runtime_root_is_entry_root=False,exact_original_cr0_cr4_efer_cpuid_unknown=True,
        low_physical_from_runtime_walk_only=True,tlb_state_captured=False,
        categorical_cause='A/B/D/E remain unresolved; no demonstrated skipped earlier Sony producer (C)',
        independent_runtime_root=runtime['root_candidate']['physical'],original_preentry_contract_recovered=False,
        original_efi_low_reservation=runtime['original_efi_low_reservation'],
        unsupported_replay='Original runtime EFI map and tables are not copied into the 512 MiB synthetic experiment'))
    return requirements,observations


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--requirements',type=Path);parser.add_argument('--observations',type=Path)
    parser.add_argument('--output',type=Path,default=OUT);args=parser.parse_args()
    if bool(args.requirements)!=bool(args.observations):parser.error('Supply both custom input files')
    args.output.mkdir(parents=True,exist_ok=True)
    requirements,observations=(load(args.requirements),load(args.observations)) if args.requirements else integrated(args.output)
    result=compare_contract(requirements,observations);write_json(args.output/'comparison.json',result)
    lines=['# Boot-contract comparison','',
        'Offline evidence comparison; no Sony execution and no automatic fix authorization.','',
        '| Requirement | Scope | Phase | Status |','|---|---|---|---|']
    for r in result['requirements']:lines.append(f'| {r["id"]} | {r["scope"]} | {r["phase"]} | {r["status"]} |')
    for r in result['requirements']:
        if r['status']!='mismatch':continue
        lines+=['',r['id']+':']
        for evidence in r['requirement_evidence']:
            lines.append('- '+(f'{evidence["path"]}:{evidence["line"]} ({evidence["text"]})' if isinstance(evidence,dict) else evidence))
    lines+=['','Counts: '+json.dumps(result['counts'],sort_keys=True),
        '', 'Unknown evidence obligations are not confirmed native ABI bugs.',
        'The proven mismatch is the unmapped first MPBS read, not proof of a particular physical backing or repair.',
        'Exact instruction and loader source references are retained in comparison.json.',
        'Runtime indices 467/56 and root 0x18351000 cannot establish pre-pmap BSS-zero state.']
    (args.output/'comparison.md').write_text('\n'.join(lines)+'\n')
    print(json.dumps(result['counts'],sort_keys=True))


if __name__=='__main__':main()
