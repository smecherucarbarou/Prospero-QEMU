"""Preflight by default; one fresh, bounded experiment with --execute."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_handoff_probe import preflight,run_once,OUT

if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true')
    parser.add_argument('--rf-corrected',action='store_true',help='Separate one-use run after documented REP/RF observer correction')
    args=parser.parse_args()
    if args.execute:
        if args.rf_corrected:
            failed=json.loads((OUT/'report.json').read_text())
            if failed.get('observer_error')!='ValueError: ffffffff80494174: unexpected register eflags':
                raise ValueError('Expected archived REP/RF observer failure missing')
        r=run_once(OUT/'rf-corrected' if args.rf_corrected else OUT);print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','new_frontier_instruction_count',
            'debugger_step_events','process_thread_helper_completed','first_init_function_completed','stop_reason','dependency',
            'observer_error','kernel_exception_vectors','timeout_reached')},indent=2))
        if r.get('observer_error') or r['timeout_reached']:sys.exit(1)
    else:print(json.dumps(preflight()[4],indent=2))
