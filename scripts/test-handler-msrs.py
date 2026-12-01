"""Measure the diagnostic register bank using own guests, not Sony code."""
import importlib.util
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json

OUT=ROOT/'evidence/globe700-handler';OUT.mkdir(parents=True,exist_ok=True)
spec=importlib.util.spec_from_file_location('msr_probe',ROOT/'scripts/test-debugextn-msr.py')
probe=importlib.util.module_from_spec(spec);spec.loader.exec_module(probe)


if __name__=='__main__':
    with (OUT/'diagnostics-claimed.json').open('x') as f:json.dump(dict(scope='Own handler-MSR diagnostic guests; zero Sony bytes',guests=2),f)
    cases=[]
    for strict in (True,False):
        r=probe.probe('EPYC',strict,handler_diagnostics=True,output=OUT/'diagnostics');cases.append(r)
        print(json.dumps({k:r.get(k) for k in ('model','strict','passed','error','run_dir')}),flush=True)
        if not r['passed']:break
    result=dict(passed=len(cases)==2 and all(r['passed'] for r in cases),cases=cases,qemu_modified=False)
    write_json(OUT/'diagnostic-suite.json',result)
    sys.exit(0 if result['passed'] else 1)
