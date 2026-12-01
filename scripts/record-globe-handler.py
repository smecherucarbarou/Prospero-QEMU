"""Preserve existing history/evidence and package the handler observation."""
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json

START='0f0515bba613811c6d455689496ae54e80cb2b80'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
OUT=ROOT/'evidence/globe700-handler'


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
    for name in ('analyze-globe-handler','verify-globe-preload','verify-globe-msr','verify-globe-handler'):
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
    directory=OUT/'execution';path=directory/'report.json'
    report=json.loads(path.read_bytes() if path.exists() else gzip.decompress(path.with_suffix('.json.gz').read_bytes()))
    run=Path(report['run_dir']);local=[];packaged=[]
    for folder in [run,*[Path(c['run_dir']) for c in json.loads((OUT/'diagnostic-suite.json').read_text())['cases']]]:
        assert folder.resolve().is_relative_to((ROOT/'runs').resolve())
        for p in folder.iterdir():
            if p.is_file():local.append(dict(path=str(p),bytes=p.stat().st_size,sha256=sha256(p)))
    for name in ('report.json','gdb-transcript.json','qmp.json'):
        source=directory/name;dest=source.with_suffix(source.suffix+'.gz')
        if source.exists():
            assert source.resolve().is_relative_to(OUT.resolve())
            raw=source.read_bytes();assert (run/name).read_bytes()==raw
            if not dest.exists():dest.write_bytes(gzip.compress(raw,mtime=0))
            assert gzip.decompress(dest.read_bytes())==raw;source.unlink()
        raw=gzip.decompress(dest.read_bytes());assert raw==(run/name).read_bytes()
        packaged.append(dict(path=dest.relative_to(ROOT).as_posix(),sha256=sha256(dest),decoded_bytes=len(raw),decoded_sha256=hashlib.sha256(raw).hexdigest()))
    saved=dict(schema='globe700-handler-preservation-v1',previous_commit=START,main=MAIN,
        branch=git('branch','--show-current'),originals=originals,previous_evidence=prior,
        qemu_cpu_modified=False,sony_attempts=1,own_diagnostic_guests=2,baseline_retired=15806,
        handler_retired=8,packaged_logs=packaged,local_run_files=local,new_execution_by_recorder=False)
    raw=(json.dumps(saved,indent=2)+'\n').encode();(OUT/'preservation.json.gz').write_bytes(gzip.compress(raw,mtime=0))
    assert gzip.decompress((OUT/'preservation.json.gz').read_bytes())==raw
    sources=('guest/sony/debugextn-capture.inc','ps5lab/debugextn.py','ps5lab/globe_handler_probe.py',
        'ps5lab/globe_handoff_probe.py','scripts/test-debugextn-msr.py','scripts/test-handler-msrs.py',
        'scripts/analyze-globe-handler.py','scripts/run-globe-handler-once.py','scripts/verify-globe-preload.py',
        'scripts/verify-globe-handler.py','scripts/record-globe-handler.py','tests/test_globe_handler.py',
        'docs/GLOBE_700_NATIVE_GP_HANDLER.md')
    paths=[ROOT/p for p in sources]+[p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']
    write_json(OUT/'manifest.json',dict(schema='globe700-handler-manifest-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(paths)]))
    print(json.dumps(dict(originals_and_qemu_unchanged=True,main_preserved=True,
        previous_evidence_files_preserved=len(prior),local_artifact_hashes=len(local),all_offline_checks_pass=True,
        new_guest_execution=False),indent=2))


if __name__=='__main__':main()
