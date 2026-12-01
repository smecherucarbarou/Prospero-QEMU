"""Explicit authored-only HLE matrix; no Sony service emulation."""
import argparse
import gzip
import json
from pathlib import Path
import shutil
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.sony_msr_probe import QEMU
from ps5lab.vmmcall_hle import PROFILE,load_profile
from ps5lab.vmmcall_hle_probe import run_case

p=argparse.ArgumentParser();p.add_argument('--profile',type=Path,default=PROFILE)
p.add_argument('--enable',action='store_true');p.add_argument('--execute',action='store_true')
p.add_argument('--output',type=Path,required=True);args=p.parse_args()
config=load_profile(args.profile,opt_in=args.enable)
if not args.execute:
    print(json.dumps(dict(profile=config,execution=False)));sys.exit(0)
args.output.mkdir(parents=True,exist_ok=False)
cases=[('default-off',load_profile(args.profile),{})]
if args.enable:
    cases +=[(name,config,dict(response=name)) for name in config['synthetic']['responses']]
    cases +=[('wrong-site',config,dict(response='synthetic-success',bad_site=True)),
             ('wrong-selector',config,dict(response='synthetic-success',bad_selector=True)),
             ('synthetic-success-repeat',config,dict(response='synthetic-success'))]
reports=[]
original_hash=sha256(KERNEL);qemu_hash=sha256(QEMU)
assert original_hash==EXPECTED
for name,cfg,options in cases:
    try:r=run_case(QEMU,cfg,name,**options)
    except Exception as exc:r=dict(name=name,passed=False,error=f'{type(exc).__name__}: {exc}')
    reports.append(r);dest=args.output/name;dest.mkdir()
    if r.get('run_dir'):
        source=Path(r['run_dir'])
        for path in source.iterdir():
            if not path.is_file():continue
            if path.suffix=='.bin' or path.name in ('gdb-transcript.json','qmp.json'):
                (dest/(path.name+'.gz')).write_bytes(gzip.compress(path.read_bytes(),mtime=0))
            else:shutil.copy2(path,dest/path.name)
    else:write_json(dest/'report.json',r)
    print(json.dumps({k:r.get(k) for k in ('name','passed','outcome','error','verified_synthetic_instruction_count','run_dir')}),flush=True)
determinism=None
if args.enable and all(r['passed'] for r in reports):
    a=next(r for r in reports if r['name']=='synthetic-success');b=next(r for r in reports if r['name']=='synthetic-success-repeat')
    determinism=dict(steps_equal=a['steps']==b['steps'],memory_differences_equal=a['memory_differences']==b['memory_differences'],
        result_equal=a['result_hex']==b['result_hex'],all_snapshot_hashes_equal=all(
            [x['sha256'] for x in a['snapshots'][phase]]==[x['sha256'] for x in b['snapshots'][phase]] for phase in a['snapshots']))
result=dict(schema='vmmcall-hle-suite-v1',passed=all(r['passed'] for r in reports) and (not determinism or all(determinism.values())),cases=reports,
            determinism=determinism,
            sony_execution_performed=False,native_instruction_credit=0,original_elf_unchanged=sha256(KERNEL)==original_hash,
            qemu_binary_unchanged=sha256(QEMU)==qemu_hash,hardware_faithful_completion_claimed=False)
write_json(args.output/'suite.json',result)
sys.exit(0 if result['passed'] else 1)
