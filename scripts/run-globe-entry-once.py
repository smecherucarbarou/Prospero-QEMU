"""Exactly one controlled experiment; durable receipt prevents automatic retries."""
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import run_once

if __name__=='__main__':
    r=run_once()
    print(json.dumps({k:r.get(k) for k in ('run_dir','first_instruction_executed',
        'verified_instruction_count','initialization_function_reached','stop_reason',
        'kernel_exception_vectors','timeout_reached','observer_error','original_unchanged')},indent=2))
