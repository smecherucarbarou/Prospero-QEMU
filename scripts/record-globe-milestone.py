"""Offline reproducibility/preservation ledger for the Globe prefix milestone."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json


def git(*args):
    return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    layout=ROOT/'evidence/globe700-layout';out=ROOT/'evidence/globe700-prefix'
    assert git('branch','--show-current')=='experimental/phase3-boot'
    assert git('rev-parse','main')=='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
    runs=[]
    for attempt in range(2):
        p=subprocess.run([sys.executable,str(ROOT/'scripts/analyze-globe-layout.py')],cwd=ROOT,capture_output=True,timeout=30)
        (layout/f'offline-analysis-{attempt+1}.log').write_bytes(p.stdout+p.stderr)
        if p.returncode:raise ValueError('Static analysis failed; see log')
        runs.append({name:sha256(layout/name) for name in ('analysis.json','prefix-plan.json')})
    assert runs[0]==runs[1]
    p=subprocess.run([sys.executable,str(ROOT/'scripts/verify-globe-prefix.py')],cwd=ROOT,capture_output=True,timeout=15)
    (out/'offline-verifier.log').write_bytes(p.stdout+p.stderr)
    if p.returncode:raise ValueError('Offline verification failed')
    old=[]
    for name in ('report.json','attempt-claimed.json','validation.json'):
        rel='evidence/prototype-700-entry/'+name
        original=subprocess.check_output(['git','show','8dda80b:'+rel],cwd=ROOT)
        assert original==(ROOT/rel).read_bytes()
        old.append(dict(path=rel,sha256=sha256(ROOT/rel),unchanged_from_start_commit=True))
    kd=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin';qemu=ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    assert sha256(KERNEL)==EXPECTED
    assert sha256(kd)=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    assert sha256(qemu)=='1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc'
    preservation=dict(schema='globe700-preservation-v1',previous_evidence=old,
        originals=[dict(path=str(p),bytes=p.stat().st_size,sha256=sha256(p)) for p in (KERNEL,kd,qemu)],
        stable_main=git('rev-parse','main'),branch=git('branch','--show-current'),
        source_qemu_changes=git('diff','--name-only','8dda80b','--','qemu-overlay'),
        static_reports_identical_on_two_offline_recomputations=runs[0],additional_qemu_execution=False)
    assert not preservation['source_qemu_changes']
    write_json(out/'preservation.json',preservation)
    paths=[ROOT/name for name in ('ps5lab/globe_layout.py','ps5lab/globe_prefix_probe.py',
        'guest/sony/globe-entry-probe.asm','scripts/analyze-globe-layout.py','scripts/globe-analysis-requirements.txt',
        'scripts/run-globe-prefix-once.py','scripts/verify-globe-prefix.py','scripts/record-globe-milestone.py',
        'tests/test_globe_layout.py','docs/GLOBE_700_LAYOUT_AND_INIT_PREFIX.md')]
    paths+=list(layout.glob('*'))+[p for p in out.glob('*') if p.name!='manifest.json']
    write_json(out/'manifest.json',dict(schema='globe700-milestone-manifest-v1',
        start_commit='8dda80b2790ee8d854037096442b71caddead920',
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(paths) if p.is_file()]))
    print(json.dumps(dict(static_reports_deterministic=True,previous_evidence_unchanged=True,
        originals_preserved=True,additional_qemu_execution=False,manifest=str(out/'manifest.json')),indent=2))


if __name__=='__main__':main()
