"""Preflight by default; at most one bounded Sony replay per output receipt."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_lbr_probe import OUT,QEMU,preflight,observe
from ps5lab.globe_handoff_probe import run_once
from ps5lab.globe_preload_probe import prepare,memory_factory,system_context
from ps5lab.harness import ROOT
from ps5lab.lbr_probe import CPU

if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true');args=parser.parse_args()
    proof=preflight()
    prepared=prepare(profiles=OUT/'profiles',qemu=QEMU,output=OUT/'preload')
    if not args.execute:print(json.dumps(proof,indent=2))
    else:
        profile=json.loads((OUT/'profiles/ram-report.json').read_text())
        cpuid=json.loads((OUT/'profiles/cpuid-hypervisor-profile.json').read_text())
        r=run_once(OUT/'execution',prepared=prepared,memory_factory=memory_factory,system_state=system_context(cpuid),
            ram_profile=profile,max_steps=20000,timeout_seconds=45,complete_large_rep=True,previous_frontier=15806,
            dependency_observer=observe,qemu=QEMU,cpu_argument=CPU)
        print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','handler_verified_instruction_count',
            'nested_handler_verified_instruction_count','handler_dependency','stop_reason','kernel_exception_vectors',
            'observer_error','timeout_reached')},indent=2))
        sys.exit(int(bool(r.get('observer_error') or r['timeout_reached'])))
