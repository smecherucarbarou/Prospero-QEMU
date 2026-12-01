"""Preservation and evidence manifest; never starts a guest or changes inputs."""
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import zipfile

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-rea'


def main():
    initial=json.loads((OUT/'initial-state.json').read_text())
    for name,entry in initial['original_inputs'].items():
        path=ROOT/name
        assert path.stat().st_size==entry['bytes'] and sha256(path)==entry['sha256'],name
    for name,digest in initial['qemu_binaries'].items():assert sha256(ROOT/name)==digest,name
    assert subprocess.check_output(['git','branch','--show-current'],cwd=ROOT).decode().strip()==initial['branch']
    assert subprocess.check_output(['git','rev-parse','main'],cwd=ROOT).decode().strip()==initial['main']
    changed=[]
    archive=ROOT/'runs/rea-initial-worktree.zip'
    with zipfile.ZipFile(archive) as z:
        for name,entry in initial['dirty_files'].items():
            assert hashlib.sha256(z.read(name)).hexdigest()==entry['sha256']
            if sha256(ROOT/name)!=entry['sha256']:changed.append(name)
    assert set(changed)=={'scripts/verify-globe-preload.py','evidence/globe700-sony-msr/independent-execution.json'},changed
    write_json(OUT/'preservation.json',dict(passed=True,original_binary_inputs_verified=len(initial['original_inputs']),
        historical_qemu_executables_verified=len(initial['qemu_binaries']),main_unchanged=True,
        original_branch_preserved=True,previous_dirty_files_preserved_in_archive=len(initial['dirty_files']),
        archive_sha256=sha256(archive),intentionally_updated_previous_files=changed,
        previous_sources_unchanged_except_final_verifier_fix=True,sony_kernel_execution_attempts_this_session=0))
    # Retain raw evidence exactly where it was, adding deterministic lossless
    # copies for Git instead of committing multi-megabyte repetitive JSON.
    compressed=[]
    for directory in (OUT,ROOT/'evidence/globe700-sony-msr'):
        for path in list(directory.rglob('*.json')):
            if path.stat().st_size<2<<20:continue
            destination=path.with_suffix(path.suffix+'.gz')
            with destination.open('wb') as stream:
                with gzip.GzipFile(filename='',mode='wb',fileobj=stream,mtime=0) as gz:gz.write(path.read_bytes())
            assert gzip.decompress(destination.read_bytes())==path.read_bytes()
            compressed.append(dict(raw=str(path.relative_to(ROOT)),gzip=str(destination.relative_to(ROOT)),
                                   original_sha256=sha256(path),compressed_sha256=sha256(destination),raw_retained=True))
    write_json(OUT/'compressed-evidence.json',compressed)
    files=[]
    for base in (OUT,ROOT/'evidence/globe700-sony-msr'):
        files.extend(p for p in base.rglob('*') if p.is_file() and p!=OUT/'manifest.json')
    source_names={p for p in initial['dirty_files'] if p.startswith(('ps5lab/','scripts/','tests/','guest/','qemu-overlay/','docs/'))}
    source_names.update(('docs/GLOBE_700_REA_FRONTIER.md','scripts/analyze-globe-frontier.py',
        'scripts/globe-rea.py','scripts/measure-rea-resources.py','scripts/prepare-globe-ghidra.py',
        'scripts/prepare-globe-ghidra-wsl.sh','scripts/rea-wsl.sh','scripts/record-globe-rea.py',
        'scripts/setup-rea-wsl.sh','scripts/test-rea-mcp.py','tests/test_capture_integrity.py'))
    sources=[ROOT/p for p in source_names]+[p for p in (ROOT/'scripts/ghidra').rglob('*') if p.is_file()]
    records=[dict(path=str(p.relative_to(ROOT)),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(set(files+sources)) if p.is_file()]
    write_json(OUT/'manifest.json',dict(schema='globe700-rea-evidence-manifest-v1',files=records,
        original_inputs_remain_local=True,original_kernel_executed_by_recorder=False,
        execution_count_from_one_historical_experiment=17280,raw_large_evidence_retained_untracked=[c['raw'] for c in compressed]))
    print(json.dumps(dict(preserved_originals=len(initial['original_inputs']),preserved_qemus=len(initial['qemu_binaries']),
        manifest_files=len(records),lossless_large_evidence_copies=len(compressed))))


if __name__=='__main__':main()
