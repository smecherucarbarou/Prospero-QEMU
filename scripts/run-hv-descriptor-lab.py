"""Opt-in descriptor experiments using the existing executable HV backend."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.experimental_hv.descriptor_controller import CASES,run
from ps5lab.experimental_hv.evidence import pack
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import sha256,write_json
from ps5lab.sony_msr_probe import QEMU

p=argparse.ArgumentParser();p.add_argument('--enable',action='store_true');p.add_argument('--execute',action='store_true')
p.add_argument('--case',choices=list(CASES));p.add_argument('--output',type=Path,required=True);a=p.parse_args()
if not a.execute:print(json.dumps(dict(enabled=a.enable,execution=False,cases=list(CASES))));sys.exit(0)
a.output.mkdir(parents=True,exist_ok=False);results=[];kernel_hash=sha256(KERNEL);qemu_hash=sha256(QEMU)
assert kernel_hash==EXPECTED
cases=({'default-off':CASES['valid']} if not a.enable else ({a.case:CASES[a.case]} if a.case else CASES))
for name,calls in cases.items():
    try:r=run(QEMU,name,calls,enabled=a.enable)
    except Exception as exc:r=dict(name=name,passed=False,error=f'{type(exc).__name__}: {exc}')
    results.append(r)
    if r.get('run_dir'):pack(r['run_dir'],a.output/name,compact_reports=True)
    print(json.dumps({k:r.get(k) for k in ('name','passed','error','verification','run_dir')}),flush=True)
determinism=None
if 'valid' in cases and 'valid-repeat' in cases and all(r['passed'] for r in results):
    first,second=(next(r for r in results if r['name']==n) for n in ('valid','valid-repeat'))
    determinism=dict(steps=first['steps']==second['steps'],deltas=first['memory_differences']==second['memory_differences'],
        snapshots=all([i['sha256'] for i in first['snapshots'][phase]]==[i['sha256'] for i in second['snapshots'][phase]] for phase in first['snapshots']))
compact=[{k:r[k] for k in ('name','passed','error','run_dir','verification') if k in r} for r in results]
summary=dict(passed=all(r['passed'] for r in results) and (not determinism or all(determinism.values())),cases=compact,determinism=determinism,
    kernel_unchanged=sha256(KERNEL)==kernel_hash,qemu_unchanged=sha256(QEMU)==qemu_hash,
    sony_execution_performed=False,native_instruction_credit=0)
write_json(a.output/'suite.json',summary);sys.exit(0 if summary['passed'] else 1)
