"""Read-only REA queries against the separately prepared Ghidra project."""
import json
from pathlib import Path
import subprocess
import sys
import os as _os
ANALYSIS = _os.environ.get('PS5LAB_ANALYSIS_DIR') or sys.exit('Set PS5LAB_ANALYSIS_DIR to your local analysis workspace (WSL path).')
REPO_WSL = _os.environ.get('PS5LAB_REPO_WSL') or sys.exit('Set PS5LAB_REPO_WSL to this repository path as seen from WSL.')

root=Path(__file__).resolve().parents[1];out=root/'evidence/experimental-hv/rea';out.mkdir(parents=True,exist_ok=True)
target=ANALYSIS+'/input/globe700-ptload-analysis.elf'
prefix=['C:/Windows/System32/wsl.exe','-d','Ubuntu','--','env','GLOBE_REA_PROJECT=1',
        'GLOBE_REA_PROJECT_PATH='+ANALYSIS+'/experimental-hv-projects/globe700.gpr',
        'bash',REPO_WSL+'/scripts/rea-wsl.sh']
jobs=[('wrapper',['decompile',target,'0xffffffff80dc24d0']),
      ('rollback',['decompile',target,'0xffffffff80dc24f0']),
      ('mailbox',['decompile',target,'0xffffffff8050b6f0']),
      ('wrapper-xrefs',['xrefs',target,'0xffffffff80dc24d0']),
      ('caller-xrefs',['xrefs',target,'0xffffffff8050b570']),
      ('rollback-xrefs',['xrefs',target,'0xffffffff80dc24f0']),
      ('wrapper-dossier',['function',target,'0xffffffff80dc24d0','--detail','complete'])]
for name,args in jobs:
    with (out/(name+'.json')).open('wb') as stdout,(out/(name+'-stderr.log')).open('wb') as stderr:
        result=subprocess.run(prefix+args+['--provider','ghidra','--json'],stdout=stdout,stderr=stderr,timeout=120)
    print(json.dumps(dict(name=name,exit_code=result.returncode)),flush=True)
    if result.returncode:sys.exit(result.returncode)
