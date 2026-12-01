import argparse
import json
import gzip
import shutil
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import write_json
from ps5lab.sony_msr_probe import QEMU
from ps5lab.vmmcall_probe import run_case

p=argparse.ArgumentParser();p.add_argument('--qemu',type=Path,default=QEMU)
p.add_argument('--output',type=Path,required=True);args=p.parse_args()
args.output.mkdir(parents=True,exist_ok=True)
cases=[]
for name,config in [('current',{}),('svm-disabled',dict(svm=False)),('svme-enabled',dict(svme=True)),
                    ('svme-without-svm',dict(svm=False,svme=True)),('nested-intercept',dict(svme=True,nested=True)),
                    ('selector-0e',dict(selector=0xe))]:
    try:r=run_case(args.qemu,name,**config)
    except Exception as exc:r=dict(name=name,passed=False,error=f'{type(exc).__name__}: {exc}')
    cases.append(r);write_json(args.output/(name+'.json'),r)
    if r.get('run_dir'):
        raw=Path(r['run_dir']);dest=args.output/name;dest.mkdir(exist_ok=True)
        for filename in ('report.json','build.json','qmp.json','launch.json','qemu-trace.log','stderr.log','layout.inc'):
            shutil.copy2(raw/filename,dest/filename)
        for filename in ('gdb-transcript.json','kernel.bin','loader.bin'):
            (dest/(filename+'.gz')).write_bytes(gzip.compress((raw/filename).read_bytes(),mtime=0))
    print(json.dumps({k:r.get(k) for k in ('name','passed','outcome','verification','error','run_dir')}),flush=True)
result=dict(passed=all(r['passed'] for r in cases),cases=cases)
write_json(args.output/'suite.json',result)
sys.exit(0 if result['passed'] else 1)
