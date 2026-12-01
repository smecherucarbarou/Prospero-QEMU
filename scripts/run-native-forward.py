"""Run one bounded native boot segment with the existing Run 16 configuration."""
import argparse
from datetime import datetime,timezone
import json
import os
from pathlib import Path
import subprocess
import shutil
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json


def main():
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('--budget',type=float,default=120)
    parser.add_argument('--resume',type=Path)
    parser.add_argument('--output',type=Path)
    parser.add_argument('--chain',type=int,default=1,choices=range(1,4),help='At most three bounded segments, with a checkpoint after each')
    args=parser.parse_args()
    if not 0<args.budget<=300:raise ValueError('Each segment must be bounded to at most 300 native execution seconds')
    stamp=datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S')
    output=(args.output or ROOT/'runs'/('native-forward-'+stamp)).resolve()
    if args.chain>1:
        output.mkdir(parents=True,exist_ok=False);resume=args.resume
        for index in range(args.chain):
            if shutil.disk_usage(ROOT).free<20<<30:raise RuntimeError('Less than 20 GiB free; preserved the last complete checkpoint')
            segment=output/f'segment-{index+1:02d}'
            command=[sys.executable,str(Path(__file__).resolve()),'--budget',str(args.budget),'--output',str(segment)]
            if resume:command+=['--resume',str(resume.resolve())]
            process=subprocess.run(command,cwd=ROOT,env=os.environ.copy())
            if process.returncode:sys.exit(process.returncode)
            capture=segment/'native-cr3-tmr-continuation-lab'
            summary=json.loads((capture/'summary.json').read_text())
            write_json(output/'chain-progress.json',dict(completed_segments=index+1,last_summary=str(capture/'summary.json'),
                verified=summary['verified_instruction_count'],instrumented=summary.get('instrumented_batch_events',0),
                callbacks=summary.get('sysinit_callbacks_completed',0),rip=summary['next_rip']))
            if summary.get('dependency') or summary.get('observer_error'):return
            resume=capture/'observer-resume.json'
            if not resume.is_file():raise RuntimeError('Bounded segment did not produce a complete observer checkpoint')
        return
    output.mkdir(parents=True,exist_ok=False)
    config=Path(__import__('os').environ.get('PS5LAB_CAPTURES_DIR', str(Path(__file__).resolve().parents[1] / 'captures')), 'run16-restart-20261122-172539/native-cr3-tmr-continuation-lab/reproducibility.json')
    build=json.loads((ROOT/'evidence/native-forward/build.json').read_text())
    old=json.loads(config.read_text())['argv'];argv=[];index=0
    while index<len(old):
        if old[index] in ('--output','--max-steps','--timeout','--ram-profile-dir'):index+=2;continue
        argv.append(old[index]);index+=1
    argv += ['--output',str(output),'--max-steps','2000000','--timeout',str(int(args.budget)+180),
             '--execution-budget',str(args.budget),'--checkpoint-on-stop','--defer-replay','--native-invlpg-batch',
             '--compact-native-snapshots',
             '--native-budget-batches',
             '--native-forward-qemu','--ram-profile-dir',build.get('profile_directory',str(ROOT/'runs/native-forward-profiles'))]
    if args.resume:argv += ['--resume-observer',str(args.resume.resolve())]
    write_json(output/'segment-command.json',dict(argv=[sys.executable,*argv],scope='Fresh native entry or complete VM/observer resume; no Run 16 regeneration'))
    print(json.dumps(dict(output=str(output),budget=args.budget,resume=str(args.resume) if args.resume else None)),flush=True)
    with (output/'execution.log').open('wb') as log:
        process=subprocess.run([sys.executable,*argv],cwd=ROOT,env=os.environ.copy(),stdout=log,stderr=subprocess.STDOUT)
    (output/'exit-code.txt').write_text(str(process.returncode))
    summary=output/'native-cr3-tmr-continuation-lab'/'summary.json'
    if summary.exists():print(summary.read_text(),flush=True)
    if process.returncode:
        print((output/'execution.log').read_text(errors='replace')[-6000:],flush=True)
    sys.exit(process.returncode)


if __name__=='__main__':main()
