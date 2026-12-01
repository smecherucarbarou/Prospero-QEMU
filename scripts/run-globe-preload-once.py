"""One new preload/EFI experiment; preflight is the default action."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_handoff_probe import run_once
from ps5lab.globe_preload_probe import prepare,memory_factory,system_context,OUT
from ps5lab.harness import new_run

if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true')
    parser.add_argument('--output',type=Path,default=OUT/'execution')
    parser.add_argument('--paging-audit',action='store_true',help='Audit generated guest paging before execution')
    args=parser.parse_args()
    diagnostic=new_run('globe-preload-paging-audit') if args.paging_audit else None
    prepared=prepare(output=diagnostic,audit_paging=args.paging_audit)
    if diagnostic:print(json.dumps(dict(paging_audit=str(diagnostic/'paging-audit.json'))))
    if args.execute:
        profile=json.loads((OUT/'ram-report.json').read_text())
        r=run_once(args.output,prepared=prepared,memory_factory=memory_factory,system_state=system_context(),
            ram_profile=profile,max_steps=20000,timeout_seconds=45,complete_large_rep=True,previous_frontier=215)
        print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','new_frontier_instruction_count',
            'first_init_function_completed','completed_routines','dependency','observer_error','kernel_exception_vectors',
            'stop_reason','timeout_reached','live_e820_matches_profile')},indent=2))
        if r.get('observer_error') or r['timeout_reached']:sys.exit(1)
    else:print(json.dumps(prepared[4]['modeled_stop'],indent=2))
