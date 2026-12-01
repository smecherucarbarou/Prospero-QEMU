"""Preserve prior work and record the independent MPBS/paging evidence."""
import gzip
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
import os as _os
ANALYSIS = _os.environ.get('PS5LAB_ANALYSIS_DIR') or sys.exit('Set PS5LAB_ANALYSIS_DIR to your local analysis workspace (WSL path).')
REPO_WSL = _os.environ.get('PS5LAB_REPO_WSL') or sys.exit('Set PS5LAB_REPO_WSL to this repository path as seen from WSL.')

OUT=ROOT/'evidence/globe700-mpbs'
SOURCES=['ps5lab/early_paging.py','guest/boot/paging-probe.asm','tests/test_early_paging.py',
    'scripts/verify-early-paging.py','scripts/analyze-mpbs-contract.py','scripts/test-early-paging.py',
    'scripts/record-mpbs.py','scripts/rea-wsl.sh','scripts/ghidra/ExpandMpbs.java',
    'scripts/ghidra/expand-mpbs-wsl.sh','docs/GLOBE_700_MPBS_PAGING.md']


def main():
    initial=json.loads((OUT/'initial-state.json').read_text())
    originals=json.loads((ROOT/'evidence/globe700-rea/initial-state.json').read_text())
    for name,row in originals['original_inputs'].items():
        assert (ROOT/name).stat().st_size==row['bytes'] and sha256(ROOT/name)==row['sha256'],name
    for name,digest in originals['qemu_binaries'].items():assert sha256(ROOT/name)==digest,name
    for name,digest in initial['untracked_hashes'].items():assert sha256(ROOT/name)==digest,name
    assert subprocess.check_output(['git','branch','--show-current'],cwd=ROOT).decode().strip()==initial['branch']
    assert subprocess.check_output(['git','rev-parse','main'],cwd=ROOT).decode().strip()==initial['main']
    previous=json.loads((ROOT/'evidence/globe700-rea/manifest.json').read_text());changed=[]
    for row in previous['files']:
        if sha256(ROOT/row['path'])!=row['sha256']:changed.append(row['path'].replace('\\','/'))
    assert changed==['scripts/rea-wsl.sh'],changed
    representation=json.loads((ROOT/'evidence/globe700-rea/representation.json').read_text())
    assert sha256(ROOT/'build/globe-rea/globe700-ptload-analysis.elf')==representation['derived_sha256']
    write_json(OUT/'preservation.json',dict(passed=True,original_binary_inputs_verified=len(originals['original_inputs']),
        qemu_executables_unchanged=len(originals['qemu_binaries']),earlier_evidence_and_sources_unchanged_except=changed,
        previous_untracked_evidence_unchanged=True,main_unchanged=True,branch_preserved=True,
        original_analysis_representation_unchanged=True,rea_reinstalled=False,sony_execution_attempts=0,
        modified_wrapper_reason='Optional project-path override; original default remains identical',
        new_ghidra_project=ANALYSIS+'/mpbs-projects/globe700.gpr'))
    compressed=[]
    for path in OUT.rglob('*.json'):
        if path.stat().st_size<1<<20:continue
        destination=path.with_suffix(path.suffix+'.gz')
        with destination.open('wb') as stream:
            with gzip.GzipFile(filename='',fileobj=stream,mode='wb',mtime=0) as z:z.write(path.read_bytes())
        assert gzip.decompress(destination.read_bytes())==path.read_bytes()
        compressed.append(dict(raw=str(path.relative_to(ROOT)),gzip=str(destination.relative_to(ROOT)),sha256=sha256(path),raw_preserved=True))
    write_json(OUT/'compressed-evidence.json',compressed)
    files=[p for p in OUT.rglob('*') if p.is_file() and p!=OUT/'manifest.json']+[ROOT/p for p in SOURCES]
    records=[dict(path=str(p.relative_to(ROOT)),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(set(files))]
    write_json(OUT/'manifest.json',dict(schema='globe700-mpbs-paging-evidence-v1',files=records,
        strict_sony_retired=15842,experimental_sony_retired=17280,new_sony_execution=False,
        paging_probe_exact_cases=10,paging_probe_total_cases=11,
        paging_probe_architectural_disagreement='RSVD #PF: Intel-SDM expectation 9, observed TCG 8; not hidden or corrected',
        firmware_uploaded=False,raw_large_files_kept_untracked=[x['raw'] for x in compressed]))
    print(json.dumps(dict(originals_verified=len(originals['original_inputs']),qemus_preserved=len(originals['qemu_binaries']),
        manifest_files=len(records),compressed_files=len(compressed))))


if __name__=='__main__':main()
