"""Fresh isolated build; historical build directories/executables are read only."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

if __name__=='__main__':
    out=ROOT/'build/globe-sony-msr';out.mkdir(parents=True,exist_ok=True)
    evidence=ROOT/'evidence/globe700-sony-msr'
    old=json.loads((evidence/'historical-qemu.json').read_text())
    for r in old:assert sha256(ROOT/r['path'])==r['sha256']
    subprocess.run([sys.executable,str(ROOT/'scripts/prepare_qemu.py')],check=True,timeout=30)
    command=[os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin/bash.exe','-lc',
        'export PATH=/ucrt64/bin:/usr/bin:$PATH; cd /d/ps5/build/globe-sony-msr; '
        'if [ ! -f build.ninja ]; then /d/ps5/third_party/qemu/configure '
        '--target-list=x86_64-softmmu --without-default-features --enable-tcg '
        '--enable-sdl --enable-pixman --disable-docs --disable-rust --disable-tools '
        '--disable-guest-agent --python=/ucrt64/bin/python || exit; fi; '
        'ninja -j 2 qemu-system-x86_64.exe']
    with (evidence/'build.log').open('wb') as log:
        result=subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,timeout=1800)
    for r in old:assert sha256(ROOT/r['path'])==r['sha256']
    assert result.returncode==0,'See isolated build.log'
    paths=[line[6:] for line in (ROOT/'qemu-overlay/patches/0006-tcg-sony-msr-experiment.patch').read_text().splitlines() if line.startswith('--- a/')]
    report=dict(qemu_sha256=sha256(out/'qemu-system-x86_64.exe'),command=command,
        historical_executables_preserved=True,source_hashes={p:sha256(ROOT/'third_party/qemu'/p) for p in paths})
    write_json(evidence/'build.json',report);print(json.dumps(report))
