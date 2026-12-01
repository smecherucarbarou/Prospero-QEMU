"""Read-only analysis of a hash-verified authorized experiment directory."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.gs_bootstrap import analyze

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('run_directory',type=Path)
a=p.parse_args()
r=analyze(a.run_directory)
print(json.dumps(dict(passed=r['passed'],retired=r['retired_before_first_fault'],
    instruction_attempts=r['instruction_attempts'],producer=hex(r['gs_producer']['rip']),
    operand_physical=r['gs_producer']['physical'],rax=hex(r['gs_producer']['after_rax']),
    effective_address=hex(r['effective_fault_address']),
    analysis=str(a.run_directory.resolve()/'bootstrap-analysis.json')),indent=2))
