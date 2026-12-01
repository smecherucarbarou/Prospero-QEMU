"""Original laboratory HV services; explicit opt-in, no Sony execution."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.experimental_hv.controller import CASES,run
from ps5lab.experimental_hv.evidence import pack
from ps5lab.experimental_hv.services import laboratory_registry
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import sha256,write_json
from ps5lab.sony_msr_probe import QEMU

p=argparse.ArgumentParser();p.add_argument('--enable',action='store_true');p.add_argument('--execute',action='store_true');p.add_argument('--output',type=Path,required=True);a=p.parse_args()
if not a.execute:print(json.dumps(dict(enabled=a.enable,registry=laboratory_registry().describe(),execution=False)));sys.exit(0)
a.output.mkdir(parents=True,exist_ok=False);results=[]
kernel_hash=sha256(KERNEL);qemu_hash=sha256(QEMU);assert kernel_hash==EXPECTED
for name,options in CASES.items():
    if not a.enable and name!='default-off':continue
    try:r=run(QEMU,name,**options)
    except Exception as exc:r=dict(name=name,passed=False,error=f'{type(exc).__name__}: {exc}')
    results.append(r)
    if r.get('run_dir'):pack(r['run_dir'],a.output/name)
    print(json.dumps({k:r.get(k) for k in ('name','passed','outcome','error','verified_authored_steps','run_dir')}),flush=True)
determinism=None
if a.enable and all(r['passed'] for r in results):
    first=next(r for r in results if r['name']=='fill-valid');second=next(r for r in results if r['name']=='fill-valid-repeat')
    determinism=dict(steps=first['steps']==second['steps'],deltas=first['memory_differences']==second['memory_differences'],
        result=first['result_hex']==second['result_hex'],snapshots=all([i['sha256'] for i in first['snapshots'][phase]]==[i['sha256'] for i in second['snapshots'][phase]] for phase in first['snapshots']))
summary=dict(passed=all(r['passed'] for r in results) and (not determinism or all(determinism.values())),
    cases=results,determinism=determinism,kernel_unchanged=sha256(KERNEL)==kernel_hash,qemu_unchanged=sha256(QEMU)==qemu_hash,
    sony_execution_performed=False,native_instruction_credit=0,backend='TCG emulated SVM; not host hardware acceleration')
write_json(a.output/'suite.json',summary);sys.exit(0 if summary['passed'] else 1)
