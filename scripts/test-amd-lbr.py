"""Runtime legacy-LBR tests using own guests and instruction-address oracles."""
import argparse
import importlib.util
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.lbr_probe import run,migration_mismatches

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--qemu',type=Path,default=ROOT/'build/globe-lbr/qemu-system-x86_64.exe')
    p.add_argument('--output',type=Path,default=ROOT/'evidence/globe700-lbr/cpu-suite');a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=False);qemu=a.qemu.resolve()
    spec=importlib.util.spec_from_file_location('msr',ROOT/'scripts/test-debugextn-msr.py')
    msr=importlib.util.module_from_spec(spec);spec.loader.exec_module(msr)
    report=dict(passed=False,qemu_sha256=sha256(qemu),history=run(qemu),sony_bytes_loaded=False)
    if report['history']['passed']:
        report['migration_mismatches']=migration_mismatches(qemu)
        report['feature_disabled']=[msr.probe('EPYC',strict,handler_diagnostics=True,
            legacy_disabled=True,output=a.output/'feature-disabled',qemu=qemu) for strict in (True,False)]
        report['unknown_sony']=msr.probe('EPYC',True,output=a.output/'unknown-sony',qemu=qemu,
                                        cpu_extra=',x-ps5lab-amd-lbr=on')
        report['passed']=(report['migration_mismatches']['passed'] and report['unknown_sony']['passed']
                          and all(r['passed'] for r in report['feature_disabled']))
    write_json(a.output/'suite.json',report)
    print(json.dumps(dict(passed=report['passed'],source_run=report['history'].get('source_run'),
                         error=report['history'].get('error')),indent=2))
    sys.exit(0 if report['passed'] else 1)
