"""Recheck plausible Phase 15 boot inputs without extraction or execution."""
from collections import Counter
import json
from pathlib import Path
import re
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.firmware_components import file_hash,parse_self,safe_relative
from ps5lab.harness import ROOT,write_json


def main():
    inventory=ROOT/'evidence/phase15/firmware-components.json';root=ROOT/'research/firmware-1060'
    previous=json.loads((ROOT/'evidence/phase15/manifest.json').read_text(encoding='utf-8'))
    if file_hash(inventory)!=previous['files']['firmware-components.json']:raise ValueError('Phase 15 inventory changed')
    data=json.loads(inventory.read_text(encoding='utf-8'));by_path={r['path']:r for r in data['components']}
    suffixes={'.bin','.sbin','.ebin','.elf','.sprx','.prx','.cup','.bix'}
    selected=[]
    for r in data['components']:
        a=r['analysis'];parent=by_path.get(r.get('parent'),{})
        top='segment_index' in r and not r['path'].startswith(('stored/','tables/','special/'))
        self_file=a['format']=='Sony SELF'
        firmware_child=parent.get('analysis',{}).get('format')=='SLB2'
        binary_suffix=bool(r.get('filesystem_path')) and Path(r['path']).suffix.lower() in suffixes
        text_dependency=r.get('filesystem_path') in ('priv/etc/spmem-prx.txt','sys/vsh_prefetch_list.dat')
        if not (top or self_file or firmware_child or binary_suffix or text_dependency):continue
        safe_relative(r['path']);p=(root/r['path']).resolve(strict=True)
        if not p.is_relative_to(root.resolve()) or file_hash(p)!=r['sha256'] or p.stat().st_size!=r['bytes']:
            raise ValueError('Candidate identity changed: '+r['path'])
        fresh=None
        if self_file:
            with p.open('rb') as stream:fresh=parse_self(stream,r['bytes'])
            if fresh!=a['self']:raise ValueError('SELF metadata differs from Phase 15: '+r['path'])
        role='opaque_binary_candidate_role_unverified'
        if top:role='PUP_component_role_from_public_ID_label'
        if firmware_child:role='nested_firmware_container_member'
        if self_file:role='system_executable_or_library_SELF_metadata'
        if text_dependency:role='static_runtime_configuration'
        if r.get('segment_id')==5 and top:role='main_kernel_label_payload_format_unknown'
        if '/eap/eap_kernel.ebin' in r['path']:role='auxiliary_ARM_kernel_SELF_metadata'
        selected.append(dict(path=r['path'],absolute_path=str(p),parent=r['parent'],
            source_offset=r.get('parent_offset'),filesystem_extents=r.get('filesystem_extents'),
            bytes=r['bytes'],sha256=r['sha256'],role=role,known_format=a['format'],
            architecture=a['architecture'],entry_from_metadata=a['entry'],
            entry_kind='SELF_program_metadata_only' if self_file else 'not independently established',
            loadable_segment_metadata=a['loadable_segments'],
            self_entries_declaring_encryption=sum(e['declared_encrypted'] for e in fresh['entries']) if fresh else None,
            accessible_instruction_stream='NOT_INDEPENDENTLY_VERIFIED',
            original_entry_register_contract_available=False,
            runtime_dependencies='Not fulfilled by file bytes; original loader/OS/platform contract unverified',
            independently_usable_boot_component_verified=False))
    out=ROOT/'evidence/phase16';out.mkdir(parents=True,exist_ok=True)
    report=dict(schema='ps5lab-phase16-boot-candidate-audit-v1',inventory_sha256=file_hash(inventory),
        candidate_count=len(selected),candidates=selected,
        role_counts=dict(Counter(r['role'] for r in selected)),
        format_counts=dict(Counter(r['known_format'] for r in selected)),
        selection='Conservative union: every SELF, every non-table PUP payload, every SLB2 member, filesystem native/opaque binary suffixes, and two runtime configuration lists. Selection does not assert a boot role.',
        sony_execution_performed=False,extraction_repeated=False,independently_usable_loader_established=False,
        independently_verified_boot_component_count=0,decision='NO_GO')
    write_json(out/'boot-candidates.json',report)
    print(json.dumps({k:v for k,v in report.items() if k!='candidates'},indent=2))


if __name__=='__main__':main()
