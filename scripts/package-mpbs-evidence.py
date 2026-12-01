"""Compact this laboratory's logs; retain every original run and binary in place."""
import gzip
import json
from pathlib import Path
import sys
import argparse
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--root',type=Path,default=ROOT/'evidence/mpbs-runtime-lab')
    out=parser.parse_args().root.resolve();rows=[]
    for run in sorted((ROOT/'runs').glob('*-globe700-scalar-handoff')):
        path=run/'report.json'
        if not path.exists():continue
        r=json.loads(path.read_text())
        if not r.get('handoff',{}).get('mpbs_laboratory'):continue
        # The separate worktree's handoff names its own laboratory output.
        target=Path(r['handoff']['preload_path']).parent
        if not target.is_absolute():target=ROOT/target
        if not target.resolve().is_relative_to(out.resolve()):continue
        files={p.name:dict(bytes=p.stat().st_size,sha256=sha256(p)) for p in run.iterdir() if p.is_file()}
        verification=target/'independent-verification.json'
        pmap=r['handoff'].get('pmap_mapping_laboratory')
        index=dict(run_dir=str(run),profile=(pmap or r['handoff']['mpbs_laboratory'])['config']['name'],
                   verified_instruction_count=r['verified_instruction_count'],count_scope=r.get('count_scope','entire single run'),
                   inferred_total_original_instructions=None if r.get('instrumented_batch_instructions') else r.get('inferred_total_original_instructions'),
                   instrumented_batch_events=r.get('instrumented_batch_instructions'),
                   mixed_instruction_event_total=r.get('mixed_instruction_event_total',r.get('inferred_total_original_instructions') if r.get('instrumented_batch_instructions') else None),
                   independent_verification_passed=verification.exists() and json.loads(verification.read_text()).get('passed',False),
                   stop_reason=r['stop_reason'],observer_error=r.get('observer_error'),files=files)
        for name in ('report.json','gdb-transcript.json','qmp.json','qemu-trace.log'):
            source=run/name
            if source.exists() and not (target/(name+'.gz')).exists():
                (target/(name+'.gz')).write_bytes(gzip.compress(source.read_bytes(),mtime=0))
        if r.get('handoff',{}).get('pmap_mapping_laboratory'):
            for source in run.glob('pmap-*.bin'):
                # RW ELF snapshots remain in the owned run; do not duplicate original Sony bytes.
                if '-rw-' in source.name:continue
                dest=target/(source.name+'.gz')
                if not dest.exists():dest.write_bytes(gzip.compress(source.read_bytes(),mtime=0))
        write_json(target/'capture-index.json',index)
        rows.append(dict(output=str(target.relative_to(out)),**{k:index[k] for k in index if k!='files'}))
    write_json(out/'experiment-index.json',dict(experiments=rows,qemu_processes=len(rows),raw_runs_preserved=True,
        original_binaries_embedded_in_package=False,large_raw_output_copies_retained_locally=True))
    print(json.dumps(dict(experiments=len(rows),index=str(out/'experiment-index.json'))))


if __name__=='__main__':main()
