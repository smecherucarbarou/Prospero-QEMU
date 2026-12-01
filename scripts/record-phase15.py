"""Archive firmware analysis metadata and verify all original inputs unchanged."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.firmware_components import file_hash
from ps5lab.bootstrap_contract import verify_archive,PHASE12_MANIFEST_SHA256
from ps5lab.harness import ROOT,write_json
from ps5lab.integration import audit_inputs


def read(path):return json.loads(path.read_text(encoding='utf-8'))


def main():
    out=ROOT/'evidence/phase15';report=read(out/'firmware-components.json')
    if report['errors']:raise ValueError('Unresolved extraction errors')
    if report['input']['sha256_before']!='6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87':
        raise ValueError('Wrong primary input')
    if file_hash(ROOT/'firmware/1060/PS5UPDATE1.PUP.dec')!=report['input']['sha256_after']:
        raise ValueError('Primary input changed')
    records=report['components'];root=ROOT/'research/firmware-1060'
    for r in records:
        path=root/r['path']
        if not path.resolve().is_relative_to(root.resolve()) or path.stat().st_size!=r['bytes'] or file_hash(path)!=r['sha256']:
            raise ValueError('Extracted artifact changed: '+r['path'])
    if len({r['path'].casefold() for r in records})!=len(records):raise ValueError('Duplicate inventory paths')
    previous=read(ROOT/'evidence/phase14/preservation.json');audit=audit_inputs()
    for actual,expected in (('files','reference_files'),('other_artifacts','other_artifacts'),
                            ('current_qemu','qemu'),('reference_worktree_status','reference_status')):
        if audit[actual]!=previous[expected]:raise ValueError('Previous input changed: '+actual)
    if file_hash(ROOT/'firmware/PS5UPDATE.PUP')!=previous['pup_sha256']:raise ValueError('13.60 PUP changed')
    prior=read(ROOT/'evidence/phase14/manifest.json')
    for name,digest in prior['files'].items():
        if file_hash(ROOT/'evidence/phase14'/name)!=digest:raise ValueError('Phase 14 evidence changed: '+name)
    integrity=verify_archive(ROOT/'evidence/phase12',PHASE12_MANIFEST_SHA256)
    tests=(ROOT/'build/phase15-python.log').read_text(encoding='utf-8')
    count=re.search(r'Ran (\d+) tests in',tests)
    if not count or '\nOK\n' not in tests or 'FAILED' in tests or 'skipped=' in tests:
        raise ValueError('Full Python/qtest suite must pass without skips')
    repeat=read(ROOT/'build/phase15-determinism.json')
    if not repeat['identical_reports'] or repeat['first_report_sha256']!=file_hash(out/'firmware-components.json'):
        raise ValueError('Current inventory not independently reproduced')
    if report['boot_experiment_justified'] or report['sony_execution_performed']:
        raise ValueError('Unexpected execution/readiness claim')
    main_commit=subprocess.check_output(['git','rev-parse','main'],cwd=ROOT,text=True).strip()
    branch=subprocess.check_output(['git','branch','--show-current'],cwd=ROOT,text=True).strip()
    if main_commit!='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8' or branch!='experimental/phase3-boot':
        raise ValueError('Branch/main preservation failed')
    for name in ('phase15-python.log','phase15-analysis.log','phase15-determinism.json'):
        shutil.copyfile(ROOT/'build'/name,out/name)
    xml=ROOT/'third_party/ps5-official-firmware-list/updatelists/updatelist.2025_0116.10.60.00.xml'
    shutil.copyfile(xml,out/'sony-updatelist-10.60.xml')
    write_json(out/'preservation.json',dict(primary_input=report['input'],inputs_unchanged=True,
        extracted_files_independently_rehashed=len(records),reference_files=audit['files'],
        other_artifacts=audit['other_artifacts'],qemu=audit['current_qemu'],reference_status=audit['reference_worktree_status'],
        prior_pup_sha256=previous['pup_sha256'],prior_phase14_evidence_files_verified=len(prior['files']),
        raw_firmware_or_extracted_binaries_committed=False,sony_instruction_modifications=0))
    sources=['ps5lab/firmware_components.py','ps5lab/exfat_reader.py',
        'scripts/analyze-firmware-1060.py','scripts/analyze-firmware-1060.ps1',
        'scripts/validate-firmware-1060.py','scripts/document-firmware-1060.py','scripts/record-phase15.py',
        'tests/test_firmware_components.py','tests/test_exfat_reader.py','README.md',
        'docs/PHASE15_REPORT.md','docs/PHASE15_1060_COMPONENTS.md','docs/PHASE15_1060_BOOT_FEASIBILITY.md']
    manifest=dict(base_commit='5e8bc392a904edd56c15fc7bc87727475655e7c8',branch=branch,stable_main=main_commit,
        primary_input_sha256=report['input']['sha256_before'],primary_input_bytes=report['input']['bytes'],
        extracted_files=len(records),extracted_bytes=report['extracted_bytes'],
        plaintext_kernel_found=report['plaintext_kernel_found'],decision=report['decision'],
        sony_execution_performed=False,qemu_changed=False,remaining_components_decrypted=False,
        python_qtest=int(count[1]),reproducible_inventory=True,
        prior_phase12_integrity=integrity,
        regression_scope='Current Python/qtest and complete static extraction replay; historical OS/SMP/CPL3/framebuffer/Vulkan not rerun; originals and QEMU hash-revalidated',
        source_sha256={name:file_hash(ROOT/name) for name in sources},
        files={p.name:file_hash(p) for p in sorted(out.iterdir()) if p.is_file() and p.name!='manifest.json'})
    write_json(out/'manifest.json',manifest)
    print(json.dumps({k:v for k,v in manifest.items() if k not in ('source_sha256','files','prior_phase12_integrity')},indent=2))


if __name__=='__main__':main()
