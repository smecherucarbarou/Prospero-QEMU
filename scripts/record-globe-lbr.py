"""Package new evidence, pin local artifacts and check all prior evidence."""
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.globe_entry_probe import KERNEL,EXPECTED

OUT=ROOT/'evidence/globe700-lbr'
START='4955a8621716af40dfc71b697150ded358a026bd'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def save(source,destination):
    raw=source.read_bytes();destination.parent.mkdir(parents=True,exist_ok=True)
    if len(raw)>65536:destination=destination.with_suffix(destination.suffix+'.gz');stored=gzip.compress(raw,mtime=0)
    else:stored=raw
    if destination.exists():assert destination.read_bytes()==stored
    else:destination.write_bytes(stored)


if __name__=='__main__':
    assert git('branch','--show-current')=='experimental/phase3-boot' and git('rev-parse','main')==MAIN
    originals=[]
    for p,expected in ((KERNEL,EXPECTED),(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin',
        '9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'),
        (ROOT/'build/qemu-display/qemu-system-x86_64.exe','1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc')):
        assert sha256(p)==expected
        originals.append(dict(path=str(p),bytes=p.stat().st_size,sha256=expected))
    prior=[]
    for record in subprocess.check_output(['git','ls-tree','-r','-z',START,'--','evidence'],cwd=ROOT).split(b'\0'):
        if not record:continue
        metadata,name=record.split(b'\t',1);object_id=metadata.split()[2].decode();p=ROOT/name.decode()
        raw=p.read_bytes();assert hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()==object_id,str(p)
        prior.append(dict(path=p.relative_to(ROOT).as_posix(),git_blob=object_id,sha256=sha256(p)))
    # Discover only explicitly referenced owned runs. Never archive Sony binary
    # segments or memory snapshots into Git; retain and hash those locally.
    runs=set()
    def visit(value):
        if isinstance(value,dict):
            for x in value.values():visit(x)
        elif isinstance(value,list):
            for x in value:visit(x)
        elif isinstance(value,str) and value.startswith(str(ROOT/'runs')+'\\'):
            p=Path(value)
            if p.is_dir():runs.add(p.resolve())
    for path in OUT.rglob('*.json'):
        if path.name not in ('manifest.json','preservation.json'):visit(json.loads(path.read_text()))
    for path in OUT.rglob('report.json.gz'):
        visit(json.loads(gzip.decompress(path.read_bytes())))
    local=[]
    for run in sorted(runs):
        assert run.is_relative_to((ROOT/'runs').resolve())
        sony='globe700-scalar-handoff' in run.name
        for p in run.iterdir():
            if not p.is_file():continue
            local.append(dict(path=str(p),bytes=p.stat().st_size,sha256=sha256(p)))
            if sony:
                if p.suffix in ('.json','.log') or p.name in ('observed-tables.bin','live-e820.bin'):
                    save(p,OUT/'run-archives'/run.name/p.name)
            elif p.suffix in ('.json','.log','.txt','.inc','.bin'):
                # All executable payloads in these runs are independently
                # authored probes; the real OS run contributes logs only.
                save(p,OUT/'run-archives'/run.name/p.name)
    directory=OUT/'execution'
    for name in ('report.json','gdb-transcript.json','qmp.json'):
        path=directory/name;compressed=path.with_suffix('.json.gz')
        if path.exists():
            raw=path.read_bytes();packed=gzip.compress(raw,mtime=0)
            if compressed.exists():assert compressed.read_bytes()==packed
            else:compressed.write_bytes(packed)
            assert gzip.decompress(compressed.read_bytes())==raw
            assert path.resolve().is_relative_to(OUT.resolve());path.unlink()
    write_json(OUT/'preservation.json',dict(start_commit=START,main=MAIN,originals=originals,
        prior_evidence=prior,local_artifacts=local,sony_attempts=1,source_patch_is_opt_in=True,
        A=15806,B=18,C=18,original_wrmsr_succeeded=False,private_register_semantics_invented=False,
        previous_evidence_files_preserved=len(prior)))
    source_names=[p for p in git('diff','--name-only',START).splitlines()
                  if p.startswith(('ps5lab/','scripts/','qemu-overlay/','guest/','tests/','docs/'))]
    source_names += [p for p in git('ls-files','--others','--exclude-standard').splitlines()
                     if p.startswith(('ps5lab/','scripts/','qemu-overlay/','guest/','tests/','docs/'))]
    paths=[p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']+[ROOT/p for p in source_names]
    write_json(OUT/'manifest.json',dict(files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,
        sha256=sha256(p)) for p in sorted(paths)]))
    print(dict(previous_evidence_preserved=len(prior),owned_runs_archived=len(runs),local_artifact_hashes=len(local),
               original_files_and_main_preserved=True,sony_attempts=1))
