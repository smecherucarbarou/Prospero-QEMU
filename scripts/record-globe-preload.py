"""Preserve originals/history and package existing logs without new execution."""
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-preload'
START='e1b321edd6c38a1ef2e85887e6f440ab8a142806'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    assert git('branch','--show-current')=='experimental/phase3-boot'
    assert git('rev-parse','main')==MAIN
    assert not git('diff','--name-only',START,'--','qemu-overlay')
    originals=[]
    for path,expected in ((KERNEL,EXPECTED),(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin',
        '9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'),
        (ROOT/'build/qemu-display/qemu-system-x86_64.exe','1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc')):
        assert sha256(path)==expected
        originals.append(dict(path=str(path),bytes=path.stat().st_size,sha256=expected))
    prior=[]
    # Check each old working file against its Git blob ID in one tree listing;
    # avoid spawning thousands of git-show processes on this Windows host.
    tree=subprocess.check_output(['git','ls-tree','-r','-z',START,'--','evidence'],cwd=ROOT)
    for entry in tree.split(b'\0'):
        if not entry:continue
        metadata,encoded_path=entry.split(b'\t',1);mode,kind,object_id=metadata.split()
        assert kind==b'blob'
        rel=encoded_path.decode('utf-8');raw=(ROOT/rel).read_bytes()
        assert hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()==object_id.decode()
        prior.append(dict(path=rel,git_blob=object_id.decode(),sha256=hashlib.sha256(raw).hexdigest()))
    # Keep the large exact JSON streams compact in Git. Raw copies remain in
    # their original run directories; verify both copies before removing only
    # the redundant, generated evidence copy. No original Sony file is touched.
    packaged=[];local=[]
    for name in ('execution','buffered-rsp'):
        directory=OUT/name;path=directory/'report.json'
        raw=path.read_bytes() if path.exists() else gzip.decompress(path.with_suffix('.json.gz').read_bytes())
        report=json.loads(raw);run=Path(report['run_dir']).resolve()
        assert run.is_relative_to((ROOT/'runs').resolve())
        for source in run.iterdir():
            if source.is_file():local.append(dict(path=str(source),bytes=source.stat().st_size,sha256=sha256(source)))
        for filename in ('report.json','gdb-transcript.json','qmp.json'):
            source=directory/filename;dest=source.with_suffix(source.suffix+'.gz')
            if source.exists():
                assert source.resolve().is_relative_to(OUT.resolve())
                raw=source.read_bytes();assert (run/filename).read_bytes()==raw
                encoded=gzip.compress(raw,mtime=0)
                if dest.exists():assert gzip.decompress(dest.read_bytes())==raw
                else:dest.write_bytes(encoded)
                assert gzip.decompress(dest.read_bytes())==raw
                source.unlink()
            if dest.exists():
                raw=gzip.decompress(dest.read_bytes())
                assert raw==(run/filename).read_bytes()
                packaged.append(dict(path=dest.relative_to(ROOT).as_posix(),
                    sha256=sha256(dest),decoded_bytes=len(raw),decoded_sha256=hashlib.sha256(raw).hexdigest()))
    result=subprocess.run([sys.executable,str(ROOT/'scripts/verify-globe-preload.py')],capture_output=True,cwd=ROOT,timeout=60)
    (OUT/'offline-verification.log').write_bytes(result.stdout+result.stderr)
    if result.returncode:raise ValueError('Offline verification failed')
    write_json(OUT/'preservation.json',dict(schema='globe700-preload-preservation-v1',previous_commit=START,
        stable_main=MAIN,branch=git('branch','--show-current'),originals=originals,previous_evidence=prior,
        new_qemu_execution_by_recorder=False,sony_attempts=2,first_stopped_by_watchdog=True,
        second_stopped_before_unknown_msr=True,own_diagnostic_guests=3,packaged_logs=packaged,local_run_files=local))
    preserved=OUT/'preservation.json';raw=preserved.read_bytes()
    (OUT/'preservation.json.gz').write_bytes(gzip.compress(raw,mtime=0))
    assert gzip.decompress((OUT/'preservation.json.gz').read_bytes())==raw
    preserved.unlink()
    sources=('ps5lab/efi_guest_map.py','ps5lab/globe_preload.py','ps5lab/globe_preload_probe.py',
        'ps5lab/globe_handoff_probe.py','ps5lab/x86_effects.py','ps5lab/gdb_remote.py',
        'guest/sony/globe-entry-probe.asm','scripts/capture-globe-ram-layout.py','scripts/capture-globe-cpuid.py',
        'scripts/prepare-globe-preload.py','scripts/run-globe-preload-once.py','scripts/verify-globe-preload.py',
        'scripts/record-globe-preload.py','tests/test_guest_preload.py','tests/test_gdb_remote.py',
        'docs/GLOBE_700_GUEST_PRELOAD.md')
    files=[ROOT/p for p in sources]+[p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']
    write_json(OUT/'manifest.json',dict(schema='globe700-preload-manifest-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(files)]))
    print(json.dumps(dict(original_kernel_kdata_qemu_unchanged=True,main_preserved=True,
        preserved_previous_evidence_files=len(prior),packaged_logs=len(packaged),local_run_files=len(local),
        verifier_passed=True,new_guest_execution=False),indent=2))


if __name__=='__main__':main()
