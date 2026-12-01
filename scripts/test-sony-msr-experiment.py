"""Own runtime suite: strict/experimental MSRs, SMP, CPL, reset and migration."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json,sha256
from ps5lab.sony_msr_probe import OUT,QEMU,run,migration_mismatches
from ps5lab.lbr_probe import run as lbr_run,migration_mismatches as lbr_mismatch
from ps5lab.msr_probe import run_probe

def main():
    suite=dict(passed=False,qemu_sha256=sha256(QEMU),sony_bytes_loaded=False)
    try:
        suite['shadow_with_lbr']=run(True);print(json.dumps(suite['shadow_with_lbr']),flush=True)
        assert suite['shadow_with_lbr']['passed']
        suite['shadow_without_lbr']=run(False);assert suite['shadow_without_lbr']['passed']
        suite['migration_config_mismatches']=migration_mismatches();assert suite['migration_config_mismatches']['passed']
        suite['legacy_lbr']=lbr_run(QEMU);assert suite['legacy_lbr']['passed']
        suite['legacy_lbr_migration_mismatches']=lbr_mismatch(QEMU);assert suite['legacy_lbr_migration_mismatches']['passed']
        spec=importlib.util.spec_from_file_location('strict_probe',ROOT/'scripts/test-debugextn-msr.py')
        msr=importlib.util.module_from_spec(spec);spec.loader.exec_module(msr)
        suite['strict_private_control']=msr.probe('EPYC',True,qemu=QEMU,output=OUT/'strict-control',cpu_extra=',x-ps5lab-amd-lbr=on')
        # This existing fixture also expects disabled legacy diagnostics to GP.
        # Enabled-LBR private faults are covered by the independent LBR guest.
        suite['strict_private_bank']=msr.probe('EPYC',True,qemu=QEMU,output=OUT/'strict-bank',handler_diagnostics=True)
        suite['ordinary_qemu64']=msr.probe('qemu64',False,qemu=QEMU,output=OUT/'ordinary-qemu64')
        for name in ('strict_private_control','strict_private_bank','ordinary_qemu64'):assert suite[name]['passed']
        suite['segment_bases']=run_probe(QEMU,strict=True);assert suite['segment_bases']['passed']
        configurations=[]
        for model in ('qemu64,x-ps5lab-strict-msr=on','EPYC','phenom,x-ps5lab-strict-msr=on'):
            argv=[str(QEMU),'-machine','pc-i440fx-11.0','-accel','tcg','-cpu',model+',x-ps5lab-sony-msr-experiment=on',
                  '-nodefaults','-nic','none','-display','none','-monitor','none','-S']
            p=subprocess.run(argv,capture_output=True,text=True,timeout=10)
            configurations.append(dict(cpu=model,returncode=p.returncode,stderr=p.stderr,
                passed=p.returncode!=0 and 'requires TCG, strict MSR and AMD Family 17h' in p.stderr))
        suite['invalid_configurations']=configurations;assert all(c['passed'] for c in configurations)
        suite['passed']=True
    except Exception as e:suite['error']=f'{type(e).__name__}: {e}'
    write_json(OUT/'runtime-suite.json',suite)
    print(json.dumps(dict(passed=suite['passed'],error=suite.get('error')),indent=2))
    return 0 if suite['passed'] else 1

if __name__=='__main__':sys.exit(main())
