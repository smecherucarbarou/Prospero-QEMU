"""Preserve the baseline, archive large derived JSON, record this iteration."""
import gzip
import json
from pathlib import Path
import re
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-entry-research'
SOURCES=['ps5lab/boot_envelope.py','ps5lab/entry_evidence.py','ps5lab/sysinit_plan.py','ps5lab/sysinit_oracle.py',
    'scripts/investigate-boot-candidates.py','scripts/build-sysinit-plan.py','scripts/compare-entry-state.py',
    'scripts/record-entry-research.py','scripts/ghidra/ExpandSysinit.java','scripts/ghidra/expand-sysinit-wsl.sh',
    'tests/test_boot_envelope.py','tests/test_entry_evidence.py','tests/test_sysinit_plan.py',
    'docs/GLOBE_700_ENTRY_RESEARCH_SYSINIT.md']


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    initial=json.loads((OUT/'initial-state.json').read_text())
    assert git('branch','--show-current')==initial['branch']
    assert git('rev-parse','main')==initial['main']
    assert not git('diff',initial['head'],'--diff-filter=MDTR','--name-only')
    for name,digest in initial['untracked'].items():assert sha256(ROOT/name)==digest,name
    originals=json.loads((ROOT/'evidence/globe700-rea/initial-state.json').read_text())
    for name,row in originals['original_inputs'].items():
        path=ROOT/name;assert path.stat().st_size==row['bytes'] and sha256(path)==row['sha256'],name
    for name,digest in originals['qemu_binaries'].items():assert sha256(ROOT/name)==digest,name
    previous=json.loads((ROOT/'evidence/globe700-boot-contract/manifest.json').read_text())
    for row in previous['files']:assert sha256(ROOT/row['path'])==row['sha256'],row['path']
    representation=json.loads((ROOT/'evidence/globe700-rea/representation.json').read_text())
    assert sha256(ROOT/'build/globe-rea/globe700-ptload-analysis.elf')==representation['derived_sha256']
    log=(OUT/'python-tests.log').read_text();tests=int(re.search(r'Ran (\d+) tests',log)[1])
    assert '\nOK\n' in log and 'FAILED' not in log
    cpu=json.loads((OUT/'cpu-runtime/runtime-suite.json').read_text());assert cpu['passed']
    plan=json.loads((OUT/'sysinit-plan.json').read_text());assert plan['frontier_snapshot']['all_active_callbacks_and_order_match']
    write_json(OUT/'preservation.json',dict(passed=True,baseline_head=initial['head'],branch=initial['branch'],
        main_unchanged=initial['main'],prior_six_raw_json_preserved=True,
        original_binary_inputs_verified=len(originals['original_inputs']),qemu_executables_unchanged=len(originals['qemu_binaries']),
        prior_boot_contract_manifest_verified=len(previous['files']),original_analysis_representation_unchanged=True,
        prior_tracked_files_modified=[],rea_or_ghidra_reinstalled=False,ghidra_changes_in_private_copy_only=True,
        original_sony_guest_runs=0,original_sony_callback_executions=0,original_kernel_or_loader_changes=False,
        firmware_uploaded=False,remote_push=False))
    compressed=[]
    for path in OUT.rglob('*.json'):
        if path.stat().st_size<128*1024:continue
        target=Path(str(path)+'.gz')
        with target.open('wb') as stream:
            with gzip.GzipFile(filename='',fileobj=stream,mode='wb',mtime=0) as archive:archive.write(path.read_bytes())
        assert gzip.decompress(target.read_bytes())==path.read_bytes()
        compressed.append(dict(raw=str(path.relative_to(ROOT)),gzip=str(target.relative_to(ROOT)),sha256=sha256(path),raw_preserved=True))
    write_json(OUT/'compressed-evidence.json',compressed)
    files=[p for p in OUT.rglob('*') if p.is_file() and p!=OUT/'manifest.json']+[ROOT/p for p in SOURCES]
    records=[dict(path=str(p.relative_to(ROOT)),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(set(files))]
    write_json(OUT/'manifest.json',dict(schema='globe700-entry-research-v1',files=records,
        strict_sony_retired=15842,experimental_sony_retired=17280,new_sony_execution=False,
        original_handoff_or_mpbs_producer_recovered=False,sysinit_retained=1261,sysinit_active_callbacks=1260,
        changed_active_plan_positions=1108,independent_original_descriptor_oracle_checks=1611,
        native_sysinit_executed=False,plan_requires_writable_range_snapshot=True,
        python_tests_passed=tests,cpu_runtime_passed=True,raw_large_files_kept_untracked=[x['raw'] for x in compressed]))
    print(json.dumps(dict(preserved=True,tests=tests,manifest_files=len(records),compressed_files=len(compressed))))


if __name__=='__main__':main()
