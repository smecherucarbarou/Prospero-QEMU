"""Preflight by default; recreate real #GP and admit a bounded native handler."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_preload_probe import prepare,memory_factory,system_context
from ps5lab.globe_handoff_probe import run_once
from ps5lab.globe_handler_probe import preflight,observe,OUT
from ps5lab.harness import ROOT


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true');args=parser.parse_args()
    prepared=prepare();trace,stop=preflight()
    if not args.execute:print(json.dumps(dict(qemu_executed=False,modeled_handler_instructions=len(trace),stop=stop),indent=2))
    else:
        profile=json.loads((ROOT/'evidence/globe700-preload/ram-report.json').read_text())
        r=run_once(OUT/'execution',prepared=prepared,memory_factory=memory_factory,system_state=system_context(),
            ram_profile=profile,max_steps=20000,timeout_seconds=45,complete_large_rep=True,
            previous_frontier=15806,dependency_observer=observe)
        print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','handler_verified_instruction_count',
            'handler_dependency','stop_reason','kernel_exception_vectors','observer_error','timeout_reached')},indent=2))
        if r.get('observer_error') or r['timeout_reached']:sys.exit(1)
