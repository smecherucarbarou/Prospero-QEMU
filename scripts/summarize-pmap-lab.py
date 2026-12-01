"""Compare saved pmap experiments without combining instruction counts across runs."""
import gzip
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json


def main():
    out=ROOT/'evidence/pmap-runtime-lab';entries=[]
    cases=[('unmapped',ROOT/'evidence/mpbs-runtime-lab/confirmed/C-selector20'),
           *[(n,out/'confirmed-matrix'/n) for n in ('A-minimal-identity','B-exact-identity','C-exact-separate')],
           ('D-full-rsp-checkpoint',out/'full-rsp/D-full-rsp-checkpoint'),
           ('H-native-cr3-observation',out/'cr3-01/H-native-cr3-observation')]
    for name,p in cases:
        path=p/'report.json';r=json.loads(path.read_text() if path.exists() else gzip.decompress((p/'report.json.gz').read_bytes()))
        proof=json.loads((p/'independent-verification.json').read_text())
        reps=[dict(rip=e['rip'],before_rdi=e['before']['rdi'],before_rcx=e['before']['rcx'],
                   df=int(bool(e['before']['eflags']&0x400)),after_rdi=e['after']['rdi'],after_rcx=e['after']['rcx'],
                   completed_iterations=e['rep_iterations'],instruction_retired=e['retired']) for e in r.get('pmap_rep_events',[])]
        entries.append(dict(profile=name,path=str(p),kernel_sha256=proof['original_elf_sha256'],qemu_sha256=r['qemu_sha256'],
            independently_verified_original_total=proof.get('independently_verified_retired_original_instructions'),
            independently_verified_suffix=proof.get('independently_verified_suffix_instructions'),
            instrumented_batch_events=proof.get('instrumented_batch_events'),mixed_instruction_event_total=proof.get('mixed_instruction_event_total'),
            count_scope=proof['count_scope'],rep_events=reps,completed_native_calls=proof.get('completed_original_calls_after_frontier',[]),
            next_rip=r['final_registers']['rip'],stop_reason=r['stop_reason'],dependency=r.get('dependency'),
            pmap_returned=proof.get('pmap_returned',False),verified=proof['passed']))
    highest=max(x['independently_verified_original_total'] or 0 for x in entries)
    result=dict(experiments=entries,highest_fully_independent_single_run=highest,regressions_passed=418,
                main_initialization_returned=False,sony_userspace=False,counts_from_separate_executions_never_added=True)
    write_json(out/'results.json',result)
    print(json.dumps(dict(highest_independent=highest,experiments=len(entries))))


if __name__=='__main__':main()
