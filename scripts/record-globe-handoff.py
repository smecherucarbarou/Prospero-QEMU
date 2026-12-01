"""Recompute new analyses offline and preserve previous milestones by hash."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json

START='9adccbf35f1a1daa119f0ed9b88880f3d91165f9'
OUT=ROOT/'evidence/globe700-handoff'


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT).decode().strip()


def main():
    assert git('branch','--show-current')=='experimental/phase3-boot'
    assert git('rev-parse','main')=='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
    assert not git('diff','--name-only',START,'--','qemu-overlay')
    passes=[]
    for repeat in (1,2):
        for name in ('analyze-globe-handoff','test-globe-derived-relocations','recover-globe-preload','verify-globe-handoff'):
            result=subprocess.run([sys.executable,str(ROOT/'scripts'/(name+'.py'))],capture_output=True,cwd=ROOT,timeout=60)
            (OUT/f'offline-{name}-{repeat}.log').write_bytes(result.stdout+result.stderr)
            if result.returncode:raise ValueError('Offline verification failed: '+name)
        passes.append({p:sha256(OUT/p) for p in ('low-contract-analysis.json','derived-relocations.json','recovered-preload.json','rf-corrected/validation.json')})
    assert passes[0]==passes[1]
    preserved=[]
    for rel in git('ls-tree','-r','--name-only',START,'--','evidence/globe700-prefix','evidence/globe700-layout','evidence/prototype-700-entry').splitlines():
        original=subprocess.check_output(['git','show',START+':'+rel],cwd=ROOT)
        assert (ROOT/rel).read_bytes()==original
        preserved.append(dict(path=rel,sha256=sha256(ROOT/rel)))
    kd=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin';qemu=ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    assert sha256(KERNEL)==EXPECTED
    assert sha256(kd)=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    assert sha256(qemu)=='1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc'
    sources=[]
    for name,url in (
        ('locore.S','https://raw.githubusercontent.com/freebsd/freebsd-src/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/amd64/amd64/locore.S'),
        ('machdep-pinned.c','https://raw.githubusercontent.com/freebsd/freebsd-src/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/amd64/amd64/machdep.c'),
        ('subr_module.c','https://raw.githubusercontent.com/freebsd/freebsd-src/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/kern/subr_module.c'),
        ('linker.h','https://raw.githubusercontent.com/freebsd/freebsd-src/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/sys/linker.h'),
        ('x86-metadata-11.h','https://raw.githubusercontent.com/freebsd/freebsd-src/release/11.0.0/sys/x86/include/metadata.h'),
        ('efi-11.h','https://raw.githubusercontent.com/freebsd/freebsd-src/release/11.0.0/sys/sys/efi.h')):
        path=ROOT/'research/globe700-public'/name
        sources.append(dict(name=name,url=url,bytes=path.stat().st_size,sha256=sha256(path),source_executed=False))
    sources.append(dict(url='https://www.intel.co.uk/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-3b-part-2-manual.pdf',purpose='RF behavior for repeated string instructions and debug traps'))
    write_json(OUT/'public-sources.json',dict(sources=sources,sony_values_imported_from_public_reference=False))
    write_json(OUT/'preservation.json',dict(schema='globe700-handoff-preservation-v1',previous_commit=START,
        stable_main=git('rev-parse','main'),branch=git('branch','--show-current'),previous_evidence=preserved,
        originals=[dict(path=str(p),bytes=p.stat().st_size,sha256=sha256(p)) for p in (KERNEL,kd,qemu)],
        two_offline_recalculations_identical=passes[0],additional_qemu_execution=False,
        new_qemu_attempts=2,first_attempt_failed_in_observer=True,second_attempt_validated=True))
    source_files=('ps5lab/globe_handoff.py','ps5lab/globe_handoff_probe.py','ps5lab/x86_effects.py','ps5lab/preload_metadata.py',
        'scripts/analyze-globe-handoff.py','scripts/test-globe-derived-relocations.py','scripts/run-globe-handoff-once.py',
        'scripts/recover-globe-preload.py','scripts/verify-globe-handoff.py','scripts/record-globe-handoff.py',
        'tests/test_globe_handoff.py','tests/test_preload_metadata.py','docs/GLOBE_700_SCALAR_HANDOFF.md')
    paths=[ROOT/p for p in source_files]+[p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']
    write_json(OUT/'manifest.json',dict(schema='globe700-handoff-manifest-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in sorted(paths)]))
    print(json.dumps(dict(offline_recomputations_identical=True,previous_evidence_preserved=len(preserved),
        original_kernel_kdata_qemu_unchanged=True,main_preserved=True,new_guest_execution_by_recorder=False),indent=2))


if __name__=='__main__':main()
