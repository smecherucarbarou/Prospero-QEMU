"""Incrementally build an isolated QEMU, restoring the historical executable."""
import argparse
import os
from datetime import datetime,timezone
from pathlib import Path
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,new_run,sha256,write_json

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--output',type=Path);a=p.parse_args()
    output=(a.output or ROOT/'build'/('amd-lbr-'+datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ'))).resolve()
    output.mkdir(parents=True,exist_ok=False)
    subprocess.run([sys.executable,str(ROOT/'scripts/prepare_qemu.py')],check=True,timeout=30)
    build=ROOT/'build/qemu-display';exe=build/'qemu-system-x86_64.exe'
    run=new_run('amd-lbr-build');backup=run/exe.name;shutil.copy2(exe,backup);previous=sha256(exe)
    # Fixed workspace command, no downloaded build helper or guest disks.
    command=[os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin/bash.exe','-lc',
             'export PATH=/ucrt64/bin:/usr/bin:$PATH; cd /d/ps5/build/qemu-display; ninja -j 2 qemu-system-x86_64.exe']
    report=dict(previous_qemu_sha256=previous,output=str(output),command=command,run_dir=str(run))
    try:
        with (run/'build.log').open('wb') as log:
            subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=240)
        shutil.copy2(exe,output/exe.name);report['built_sha256']=sha256(output/exe.name)
    finally:
        shutil.copy2(backup,exe)
        report['historical_executable_restored']=sha256(exe)==previous
        write_json(run/'build.json',report)
        shutil.copy2(run/'build.log',output/'build.log')
        shutil.copy2(run/'build.json',output/'build.json')
    assert report['historical_executable_restored']
    print(report)
