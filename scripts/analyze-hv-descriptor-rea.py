"""Bounded REA/Ghidra reads of the existing targeted project, no auto-analysis."""
import json
import argparse
from pathlib import Path
import subprocess
import os as _os
ANALYSIS = _os.environ.get('PS5LAB_ANALYSIS_DIR') or sys.exit('Set PS5LAB_ANALYSIS_DIR to your local analysis workspace (WSL path).')
REPO_WSL = _os.environ.get('PS5LAB_REPO_WSL') or sys.exit('Set PS5LAB_REPO_WSL to this repository path as seen from WSL.')

root=Path(__file__).resolve().parents[1]
out=root/'evidence/experimental-hv-descriptor/rea'
out.mkdir(parents=True,exist_ok=True)
target=ANALYSIS+'/input/globe700-ptload-analysis.elf'
p=argparse.ArgumentParser();p.add_argument('--only',choices=('caller','mailbox','address-conversion','clear'));a=p.parse_args()
prefix=['C:/Windows/System32/wsl.exe','-d','Ubuntu','--','env','GLOBE_REA_PROJECT=1',
    'GLOBE_REA_PROJECT_PATH='+ANALYSIS+'/hv-descriptor-projects/globe700.gpr',
    'bash',REPO_WSL+'/scripts/rea-wsl.sh']
for name,address in [('caller',0xffffffff8050b570),('mailbox',0xffffffff8050b6f0),
                     ('address-conversion',0xffffffff80aa59a0),('clear',0xffffffff80494140)]:
    if a.only and name!=a.only:continue
    args=prefix+['function',target,hex(address),'--detail','complete','--provider','ghidra','--json']
    with (out/(name+'.json')).open('wb') as stdout,(out/(name+'-stderr.log')).open('wb') as stderr:
        r=subprocess.run(args,stdout=stdout,stderr=stderr,timeout=150)
    print(json.dumps(dict(name=name,exit_code=r.returncode)),flush=True)
    if r.returncode:raise SystemExit(r.returncode)
