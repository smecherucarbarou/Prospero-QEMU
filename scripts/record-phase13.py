"""Record the offline audit, input preservation and current validation scope."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.bootstrap_contract import audit_contract
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.integration import audit_inputs


def main():
    out=ROOT/'evidence/phase13';out.mkdir(parents=True,exist_ok=True)
    before=audit_inputs()
    baseline=json.loads((ROOT/'evidence/phase12/input-audit.json').read_text())
    for key in ('files','other_artifacts','current_qemu','reference_worktree_status'):
        if before[key]!=baseline[key]:raise ValueError('Preserved input changed: '+key)
    capture=ROOT/'research/kernel-1360'
    capture_head=subprocess.check_output(['git','-C',str(capture),'rev-parse','HEAD'],text=True).strip()
    capture_status=subprocess.check_output(['git','-C',str(capture),'status','--short'],text=True)
    tracked=subprocess.check_output(['git','-C',str(capture),'ls-tree','-r','--name-only','HEAD'],text=True).splitlines()
    git_inventory=dict(commit=capture_head,status=capture_status,tracked_files=tracked,
        files={name:dict(bytes=(capture/name).stat().st_size,sha256=sha256(capture/name))
               for name in (*tracked,'kernel-13.60-live.bin')},
        original_console_cpu_checkpoint_identified=False)
    sony_before=sorted(p.name for p in (ROOT/'runs').glob('*-sony-*') if p.is_dir())
    result=audit_contract(capture/'kernel-13.60-live.bin',capture/'kernel-13.60-live.bin.json',ROOT/'evidence/phase12')
    second=audit_contract(capture/'kernel-13.60-live.bin',capture/'kernel-13.60-live.bin.json',ROOT/'evidence/phase12')
    if result!=second:raise ValueError('Offline audit is not deterministic')
    if result['decision']['selected']!='B' or result['decision']['sony_executed_in_phase13']:
        raise ValueError('Unexpected boot-model decision')
    after=audit_inputs()
    if before!=after:raise ValueError('Original inputs changed during audit')
    if sony_before!=sorted(p.name for p in (ROOT/'runs').glob('*-sony-*') if p.is_dir()):
        raise ValueError('Offline audit created a Sony execution directory')
    tests=(ROOT/'build/phase13-python.log').read_text()
    if not re.search(r'Ran 97 tests in',tests) or '\nOK\n' not in tests or 'FAILED' in tests or 'skipped=' in tests:
        raise ValueError('Expected passing full Python/qtest suite without skips')
    cli=json.loads((ROOT/'build/phase13-cli-validation.json').read_text())
    if cli.get('normal_exit')!=0 or cli.get('require_authentic_ready_exit')!=3 or not cli.get('identical_reports'):
        raise ValueError('Readiness gate or CLI determinism was not validated')
    write_json(out/'bootstrap-contract.json',result)
    write_json(out/'capture-inventory.json',git_inventory)
    write_json(out/'preservation.json',dict(inputs_unchanged=True,
        reference_files=after['files'],other_artifacts=after['other_artifacts'],qemu=after['current_qemu'],
        reference_status=after['reference_worktree_status'],capture_status=capture_status,
        new_sony_execution_during_offline_audit=False))
    shutil.copyfile(capture/'kernel-13.60-live.bin.json',out/'capture-metadata.json')
    for name in ('phase13-python.log','phase13-cli.log','phase13-readiness.log','phase13-cli-validation.json'):
        shutil.copyfile(ROOT/'build'/name,out/name)
    sources=[dict(url='https://www.playstation.com/en-us/support/hardware/back-up-ps5-data-USB/',
        reviewed='2026-11-15',finding='Documents backup of user games/apps, saved data, media and settings; does not describe a CPU/MSR kernel checkpoint export'),
        dict(url='https://www.playstation.com/en-us/support/hardware/ps5/system-software/',
        reviewed='2026-11-15',finding='Documents update/reinstallation PUP use on a console; does not document raw emulator kernel/bootstrap input'),
        dict(url='https://sonyinteractive.com/en/news/blog/showing-your-game-to-playstation/',
        reviewed='2026-11-15',finding='Documents partner approval and agreement for development resources; no public promise of a privileged kernel 13.60 snapshot or boot ABI')]
    write_json(out/'authorized-interface-review.json',dict(primary_public_sources=sources,
        public_export_interface_for_missing_state_identified=False,
        limitation='This source review does not prove no authorized interface exists; restricted partner capabilities/access are unverified',
        contact_or_console_operations_performed=False))
    new_sources=['ps5lab/bootstrap_contract.py','scripts/audit-bootstrap-contract.py',
        'scripts/audit-bootstrap-contract.ps1','scripts/record-phase13.py','tests/test_bootstrap_contract.py',
        'docs/PHASE13_REPORT.md','README.md']
    manifest=dict(base_commit='af858a4a7203d6506eea2860b01eb86892783903',branch='experimental/phase3-boot',
        stable_main=subprocess.check_output(['git','rev-parse','main'],cwd=ROOT,text=True).strip(),
        decision='B',sony_executed_in_phase13=False,qemu_changed=False,sony_bytes_patched=0,
        readiness_verified=False,offline_audit_passed=True,deterministic=True,python_qtest=97,
        prior_phase12_archive_integrity=result['integrity'],
        regression_scope='Current: Python/qtest and offline CLI. Phase 12 OS/SMP/CPL3/framebuffer/Vulkan evidence hash-revalidated, not rerun',
        source_sha256={name:sha256(ROOT/name) for name in new_sources},
        files={p.name:sha256(p) for p in out.iterdir() if p.is_file() and p.name!='manifest.json'})
    write_json(out/'manifest.json',manifest)
    print(json.dumps({k:v for k,v in manifest.items() if k not in ('files','source_sha256')},indent=2))


if __name__=='__main__':main()
