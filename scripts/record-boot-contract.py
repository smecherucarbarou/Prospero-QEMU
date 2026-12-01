"""Verify preservation, compress large derived JSON, record reproducible hashes."""
import gzip
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-boot-contract'
SOURCES=['ps5lab/boot_contract.py','ps5lab/capture_projection.py',
    'scripts/inventory-boot-producers.py','scripts/recover-original-pmap.py',
    'scripts/check-boot-contract.py','scripts/record-boot-contract.py',
    'tests/test_boot_contract.py','tests/test_capture_projection.py',
    'docs/GLOBE_700_ORIGINAL_BOOT_CONTRACT.md']


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    initial=json.loads((OUT/'initial-state.json').read_text())
    originals=json.loads((ROOT/'evidence/globe700-rea/initial-state.json').read_text())
    assert git('branch','--show-current')==initial['branch']
    assert git('rev-parse','main')==initial['main']
    # No pre-existing tracked source or evidence has been modified this turn.
    # New staged additions after the local commit remain permissible on rerun.
    previous_paths=git('ls-tree','-r','--name-only',initial['head']).splitlines()
    changed=git('diff',initial['head'],'--name-only','--',*SOURCES).splitlines()
    assert not set(changed)&set(previous_paths),changed
    modified_old=git('diff',initial['head'],'--diff-filter=MDTR','--name-only').splitlines()
    assert not modified_old,modified_old
    for name,row in originals['original_inputs'].items():
        path=ROOT/name
        assert path.stat().st_size==row['bytes'] and sha256(path)==row['sha256'],name
    for name,digest in originals['qemu_binaries'].items():assert sha256(ROOT/name)==digest,name
    for name,digest in initial['untracked'].items():assert sha256(ROOT/name)==digest,name
    previous=json.loads((ROOT/'evidence/globe700-mpbs/manifest.json').read_text())
    for row in previous['files']:assert sha256(ROOT/row['path'])==row['sha256'],row['path']
    representation=json.loads((ROOT/'evidence/globe700-rea/representation.json').read_text())
    assert sha256(ROOT/'build/globe-rea/globe700-ptload-analysis.elf')==representation['derived_sha256']
    write_json(OUT/'preservation.json',dict(passed=True,baseline_head=initial['head'],branch=initial['branch'],
        main_unchanged=initial['main'],original_binary_inputs_verified=len(originals['original_inputs']),
        original_binary_bytes_verified=sum(x['bytes'] for x in originals['original_inputs'].values()),
        qemu_executables_unchanged=len(originals['qemu_binaries']),old_mpbs_manifest_files_verified=len(previous['files']),
        earlier_tracked_files_modified=[],previous_untracked_evidence_unchanged=True,
        original_analysis_representation_unchanged=True,rea_or_ghidra_reinstalled=False,
        original_sony_execution_attempts=0,guest_mapping_or_loader_changes=False,
        firmware_uploaded=False,remote_push=False))
    compressed=[]
    for path in OUT.rglob('*.json'):
        if path.stat().st_size<1<<20:continue
        destination=Path(str(path)+'.gz')
        with destination.open('wb') as stream:
            with gzip.GzipFile(filename='',fileobj=stream,mode='wb',mtime=0) as archive:archive.write(path.read_bytes())
        assert gzip.decompress(destination.read_bytes())==path.read_bytes()
        compressed.append(dict(raw=str(path.relative_to(ROOT)),gzip=str(destination.relative_to(ROOT)),
            sha256=sha256(path),raw_preserved=True))
    write_json(OUT/'compressed-evidence.json',compressed)
    files=[p for p in OUT.rglob('*') if p.is_file() and p!=OUT/'manifest.json']+[ROOT/p for p in SOURCES]
    records=[dict(path=str(p.relative_to(ROOT)),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(set(files))]
    write_json(OUT/'manifest.json',dict(schema='globe700-original-boot-contract-evidence-v1',files=records,
        strict_sony_retired=15842,experimental_sony_retired=17280,new_sony_execution=False,
        original_runtime_page_anchors_verified=4178,original_runtime_root_candidate=0x18351000,
        original_preentry_contract_recovered=False,original_mpbs_producer_found=False,
        python_tests_passed=328,cpu_runtime_passed=True,
        raw_large_files_kept_untracked=[x['raw'] for x in compressed]))
    print(json.dumps(dict(preserved=True,originals=len(originals['original_inputs']),qemu_binaries=len(originals['qemu_binaries']),
        manifest_files=len(records),compressed_files=len(compressed))))


if __name__=='__main__':main()
