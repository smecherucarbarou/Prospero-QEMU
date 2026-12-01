"""Preflight by default. --execute admits exactly one new bounded experiment."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_prefix_probe import prepare, run_once

if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true');args=parser.parse_args()
    if args.execute:
        r=run_once()
        print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','initialization_function_entered',
            'initialization_function_completed','stop_reason','observer_error','timeout_reached','kernel_exception_vectors','original_unchanged')},indent=2))
        if not r.get('admitted_prefix_validated') or r.get('observer_error'):sys.exit(1)
    else:print(json.dumps(prepare()[-1],indent=2))
