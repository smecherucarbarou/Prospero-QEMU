"""Repeatable local REA queries at original Sony virtual addresses.

Example: python scripts/globe-rea.py function 0xffffffff808c47f0 --output PATH
Database identity and exact PT_LOAD byte attestations live in globe700-rea.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256
import os as _os
ANALYSIS = _os.environ.get('PS5LAB_ANALYSIS_DIR') or sys.exit('Set PS5LAB_ANALYSIS_DIR to your local analysis workspace (WSL path).')
REPO_WSL = _os.environ.get('PS5LAB_REPO_WSL') or sys.exit('Set PS5LAB_REPO_WSL to this repository path as seen from WSL.')

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('operation',choices=['inspect','function','instructions','decompile',
    'procedure-references','inspect-native-instruction','resolve-native-call-targets','trace-native-values'])
parser.add_argument('selector',nargs='?')
parser.add_argument('--output',type=Path)
parser.add_argument('--direction',choices=['incoming','outgoing','both'])
args=parser.parse_args()
assert sha256(KERNEL)==EXPECTED
manifest=json.loads((ROOT/'evidence/globe700-rea/representation.json').read_text())
assert sha256(ROOT/'build/globe-rea/globe700-ptload-analysis.elf')==manifest['derived_sha256']
command=['C:/Windows/System32/wsl.exe','-d','Ubuntu','--','env','GLOBE_REA_PROJECT=1',
    'bash',REPO_WSL+'/scripts/rea-wsl.sh',args.operation,
    ANALYSIS+'/input/globe700-ptload-analysis.elf']
if args.selector:command.append(args.selector)
if args.direction:command+=['--direction',args.direction]
command+=['--provider','ghidra','--json']
result=subprocess.run(command,capture_output=True,timeout=180)
if args.output:
    args.output.parent.mkdir(parents=True,exist_ok=True);args.output.write_bytes(result.stdout)
else:sys.stdout.buffer.write(result.stdout)
sys.stderr.buffer.write(result.stderr)
raise SystemExit(result.returncode)
