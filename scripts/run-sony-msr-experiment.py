"""One fresh bounded Sony execution, gated on completed own CPU tests."""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,new_run,sha256,write_json
from ps5lab.sony_msr_probe import OUT,QEMU,EXPERIMENT_CPU
from ps5lab.globe_preload_probe import prepare,memory_factory,system_context
from ps5lab.globe_handoff_probe import run_once

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--execute',action='store_true')
    parser.add_argument('--paging-audit',action='store_true',help='Audit generated guest paging before execution')
    args=parser.parse_args()
    suite=json.loads((OUT/'runtime-suite.json').read_text())
    assert suite['passed'] and suite['qemu_sha256']==sha256(QEMU)
    profiles=OUT/'profiles'
    for script,extra,receipt in (('capture-globe-ram-layout.py',[],'ram-report.json'),
            ('capture-globe-cpuid.py',[],'cpuid-profile.json'),
            ('capture-globe-cpuid.py',['--with-hypervisor'],'cpuid-hypervisor-profile.json')):
        if not (profiles/receipt).exists():
            subprocess.run([sys.executable,str(ROOT/'scripts'/script),'--qemu',str(QEMU),'--output',str(profiles),
                '--cpu',EXPERIMENT_CPU,*extra],check=True,timeout=45)
    ram=json.loads((profiles/'ram-report.json').read_text())
    cpuid=json.loads((profiles/'cpuid-hypervisor-profile.json').read_text())
    oldram=json.loads((ROOT/'evidence/globe700-lbr/profiles/ram-report.json').read_text())
    oldcpu=json.loads((ROOT/'evidence/globe700-lbr/profiles/cpuid-hypervisor-profile.json').read_text())
    assert ram['e820_sha256']==oldram['e820_sha256'] and ram['e820']==oldram['e820']
    assert cpuid['rows']==oldcpu['rows'] and cpuid['measured_state']==oldcpu['measured_state']
    diagnostic=new_run('globe-sony-msr-paging-audit') if args.paging_audit else None
    prepared=prepare(profiles=profiles,qemu=QEMU,output=diagnostic or OUT/'preload',audit_paging=args.paging_audit)
    if diagnostic:
        print(json.dumps(dict(paging_audit=str(diagnostic/'paging-audit.json'))))
        if not args.execute:return
    assumptions=dict(classification='Class B: synthetic Sony MSR compatibility',cpu=EXPERIMENT_CPU,
        control_write_values=[1],control_bit0_not_remapped=True,
        bank_indices=list(range(0xc0000110,0xc0000118)),bank_reset_hypothesis=[0]*8,
        exception_updates=False,branch_recording_side_effects=False,legacy_lbr_coupling=False,
        migration='explicit per-vCPU version1 subsection; incompatible enabled/disabled configurations rejected',
        reset='per-vCPU zero initialization is a laboratory hypothesis',hardware_authenticated=False)
    write_json(OUT/'assumptions.json',assumptions)
    if not args.execute:print(json.dumps(assumptions));return
    system=system_context(cpuid)
    system.update(_sony_msr_experiment=True,_sony_shadow={n:0 for n in range(0xc000010f,0xc0000118)})
    r=run_once(OUT/'execution',prepared=prepared,memory_factory=memory_factory,system_state=system,ram_profile=ram,
        max_steps=26000,timeout_seconds=120,complete_large_rep=True,previous_frontier=15806,
        qemu=QEMU,cpu_argument=EXPERIMENT_CPU)
    print(json.dumps({k:r.get(k) for k in ('run_dir','verified_instruction_count','stop_reason','dependency',
        'completed_routines','kernel_exception_vectors','observer_error','timeout_reached')},indent=2))
    if r.get('observer_error') or r['timeout_reached']:raise RuntimeError('See bounded experimental evidence')
    spec=importlib.util.spec_from_file_location('independent_rsp',ROOT/'scripts/verify-globe-preload.py')
    verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
    proof=verifier.verify_capture(OUT/'execution',previous_frontier=15806,synthetic_sony=True,cpu_profile=cpuid)
    write_json(OUT/'independent-execution.json',proof)

if __name__=='__main__':main()
