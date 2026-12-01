"""Package existing captures and verify preserved evidence; no new QEMU runs."""
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json

START='67b81922e1ae5f41896352d9fba9c2a18ef1261b'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
OUT=ROOT/'evidence/globe700-msr'


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    assert git('branch','--show-current')=='experimental/phase3-boot' and git('rev-parse','main')==MAIN
    assert not git('diff','--name-only',START,'--','qemu-overlay','scripts/prepare_qemu.py')
    originals=[]
    for path,expected in ((KERNEL,EXPECTED),(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin',
        '9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'),
        (ROOT/'build/qemu-display/qemu-system-x86_64.exe','1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc')):
        assert sha256(path)==expected
        originals.append(dict(path=str(path),bytes=path.stat().st_size,sha256=expected))
    for name in ('analyze-globe-debugextn','verify-globe-preload','verify-globe-msr'):
        result=subprocess.run([sys.executable,str(ROOT/'scripts'/(name+'.py'))],capture_output=True,cwd=ROOT,timeout=60)
        (OUT/('offline-'+name+'.log')).write_bytes(result.stdout+result.stderr)
        if result.returncode:raise ValueError('Offline verification failed: '+name)
    tree=subprocess.check_output(['git','ls-tree','-r','-z',START,'--','evidence'],cwd=ROOT);prior=[]
    for entry in tree.split(b'\0'):
        if not entry:continue
        metadata,encoded_path=entry.split(b'\t',1);mode,kind,object_id=metadata.split();assert kind==b'blob'
        rel=encoded_path.decode('utf-8');raw=(ROOT/rel).read_bytes()
        assert hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()==object_id.decode()
        prior.append(dict(path=rel,git_blob=object_id.decode(),sha256=hashlib.sha256(raw).hexdigest()))
    local=[];packaged=[];directory=OUT/'sony-fault'
    path=directory/'report.json';report=json.loads(path.read_bytes() if path.exists() else gzip.decompress(path.with_suffix('.json.gz').read_bytes()))
    for run in [Path(report['run_dir']),*[Path(c['run_dir']) for c in json.loads((OUT/'own-msr-suite.json').read_text())['cases']]]:
        assert run.resolve().is_relative_to((ROOT/'runs').resolve())
        for source in run.iterdir():
            if source.is_file():local.append(dict(path=str(source),bytes=source.stat().st_size,sha256=sha256(source)))
    run=Path(report['run_dir'])
    for name in ('report.json','gdb-transcript.json','qmp.json'):
        source=directory/name;dest=source.with_suffix(source.suffix+'.gz')
        if source.exists():
            assert source.resolve().is_relative_to(OUT.resolve())
            raw=source.read_bytes();assert (run/name).read_bytes()==raw
            if not dest.exists():dest.write_bytes(gzip.compress(raw,mtime=0))
            assert gzip.decompress(dest.read_bytes())==raw
            source.unlink()
        raw=gzip.decompress(dest.read_bytes());assert raw==(run/name).read_bytes()
        packaged.append(dict(path=dest.relative_to(ROOT).as_posix(),sha256=sha256(dest),decoded_bytes=len(raw),decoded_sha256=hashlib.sha256(raw).hexdigest()))
    saved=dict(schema='globe700-msr-preservation-v1',previous_commit=START,main=MAIN,
        branch=git('branch','--show-current'),originals=originals,previous_evidence=prior,
        qemu_cpu_behavior_modified=False,qemu_rebuilt=False,sony_attempts=1,own_diagnostic_guests=4,
        packaged_logs=packaged,local_run_files=local,new_execution_by_recorder=False)
    raw=(json.dumps(saved,indent=2)+'\n').encode();(OUT/'preservation.json.gz').write_bytes(gzip.compress(raw,mtime=0))
    assert gzip.decompress((OUT/'preservation.json.gz').read_bytes())==raw
    sources=('guest/sony/globe-entry-probe.asm','guest/sony/debugextn-capture.inc','ps5lab/debugextn.py',
        'ps5lab/globe_handoff_probe.py','ps5lab/globe_msr_fault.py','scripts/analyze-globe-debugextn.py',
        'scripts/test-debugextn-msr.py','scripts/run-globe-msr-once.py','scripts/verify-globe-preload.py',
        'scripts/verify-globe-msr.py','scripts/record-globe-msr.py','tests/test_debugextn.py',
        'docs/GLOBE_700_DEBUGEXTN_CONTRACT.md')
    paths=[ROOT/p for p in sources]+[p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']
    write_json(OUT/'manifest.json',dict(schema='globe700-msr-manifest-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(paths)]))
    print(json.dumps(dict(originals_and_qemu_unchanged=True,main_preserved=True,
        previous_evidence_files_preserved=len(prior),local_artifact_hashes=len(local),all_offline_checks_pass=True,
        new_guest_execution=False),indent=2))


if __name__=='__main__':main()
