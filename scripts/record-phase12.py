"""Archive bounded diagnostic evidence, never complete proprietary images."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.gs_bootstrap import analyze
from ps5lab.integration import audit_inputs


def main():
    out=ROOT/'evidence/phase12';out.mkdir(parents=True,exist_ok=True)
    read=lambda p:json.loads(Path(p).read_text())
    selections={}
    def archive(label,run):
        run=Path(run).resolve(strict=True)
        if not run.is_relative_to(ROOT/'runs'):raise ValueError('Expected owned run')
        target=out/label;target.mkdir(parents=True,exist_ok=True)
        names={'launch.json','inputs.json','report.json','entry-observation.json','bootstrap-history.json',
            'bootstrap-analysis.json','qmp.json','gdb-transcript.json','qemu-trace.log','debugcon.log',
            'serial.log','stderr.log','stdout.log','bootstrap-tables.bin','fault-tables.bin','physical-zero.bin',
            'mailbox.bin','zero.bin','titania.log'}
        for p in run.iterdir():
            if p.is_file() and (p.name in names or re.fullmatch(r'tables-[a-z0-9-]+\.bin',p.name)):
                shutil.copyfile(p,target/p.name)
        selections[label]=dict(source_run=str(run),files={p.name:sha256(p) for p in target.iterdir() if p.is_file()})
    runs=[]
    for mode in ('custom','upstream'):
        log=(ROOT/f'build/phase12-{mode}-verified.log').read_text()
        match=re.search(r'REPORT=(.+)',log)
        if not match:raise ValueError('Missing run path')
        run=Path(match[1].strip()).parent
        result=analyze(run);runs.append(result);archive(mode,run)
    if runs[0]['full_history']!=runs[1]['full_history'] or runs[0]['exception']!=runs[1]['exception']:
        raise ValueError('Custom/upstream architectural histories differ')
    suites={}
    for key,filename in dict(os='phase6-suite.json',boot='phase3-boot-suite.json',
        msr='phase7-msr-suite.json',graphics='graphics-suite.json',smp='phase8-smp-suite.json',
        privilege='phase9-final.json',privilege_single='phase9-single.json',integration='phase10-integration-suite.json').items():
        suite=read(ROOT/'build'/filename)
        if not suite['passed']:raise ValueError('Regression failed: '+key)
        suites[key]=suite;write_json(out/(key+'-suite.json'),suite)
        for i,c in enumerate(suite.get('cases',[])):
            if 'run_dir' in c:archive('regression/'+key+'/'+str(i+1),c['run_dir'])
        for i,c in enumerate(suite.get('cli_cases',[])):archive('regression/integration-cli/'+str(i+1),c['run_dir'])
        if 'repeat_run' in suite:archive('regression/boot/repeat',suite['repeat_run'])
        if key=='os':archive('regression/os/suite',suite['run_dir'])
    if not suites['os']['cross_boot_persistence_verified']:raise ValueError('Persistent storage not verified')
    synthetic=read(ROOT/'build/phase12/synthetic-suite.json')
    if not synthetic['passed'] or not synthetic['identical_guest']:raise ValueError('Synthetic A/B failed')
    write_json(out/'synthetic-suite.json',synthetic)
    for i,c in enumerate(synthetic['cases']):archive('synthetic/'+str(i+1),c['run_dir'])
    text=(ROOT/'build/phase12-regression.log').read_text()
    native={}
    for m in re.finditer(r'(?m)^\{',text):
        try:r=json.JSONDecoder().raw_decode(text[m.start():])[0]
        except json.JSONDecodeError:continue
        if not r.get('passed') or 'run_dir' not in r:continue
        for name,suffix in (('backend','gpu-backend'),('bridge','gpu-guest-bridge'),('queue','gpu-command-queue'),('texture','gpu-texture')):
            if Path(r['run_dir']).name.endswith(suffix):
                native[name]=r['results']['native_checks'];archive('regression/native/'+name,r['run_dir'])
    if native!=dict(backend=171,bridge=27,queue=22,texture=22):raise ValueError('GPU results differ')
    unit=(ROOT/'build/phase12-python-final.log').read_text()
    if not re.search(r'Ran 91 tests in',unit) or '\nOK\n' not in unit or 'FAILED' in unit or 'skipped=' in unit:
        raise ValueError('Full unskipped Python/qtest suite not verified')
    current=audit_inputs();previous=read(ROOT/'evidence/phase10/phase10-audit.json')
    if current['files']!=previous['files'] or current['other_artifacts']!=previous['other_artifacts']:
        raise ValueError('Original inputs/reference artifacts changed')
    write_json(out/'input-audit.json',current)
    qemu=sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')
    if qemu!=read(ROOT/'evidence/phase11/manifest.json')['qemu_sha256']:raise ValueError('QEMU changed')
    reference=ROOT/'third_party/ps5-kernel-qemu'
    ref_sources=['wp3_boot/trampoline.asm','wp3_boot/patches.inc','wp3_boot/params.inc',
        'wp3_boot/meta.inc','ps5_wp2/machine_init_disasm.txt','ps5_wp2/wp2_1_machine_init_loader_contract.txt',
        'worklog_full_history.md','serial.log','run.sh','build_kernel.py']
    audit=dict(commit=subprocess.check_output(['git','-C',str(reference),'rev-parse','HEAD'],text=True).strip(),
        local_status=subprocess.check_output(['git','-C',str(reference),'status','--short'],text=True),
        files={p:sha256(reference/p) for p in ref_sources},source_read_only=True,reference_loader_executed=False,
        observations=['trampoline.asm writes GS_BASE to a constructed scratch pcpu and KERNEL_GS_BASE=0',
            'trampoline.asm applies patch_table before handoff; actual PATCH_COUNT=676, introductory comment says 41',
            'patches.inc includes CFI disabling, hypercall substitutions and other behavioral replacements',
            'trampoline.asm also creates metadata/parameters and corrupts ACPI discovery signatures',
            'historical logs are not hash-bound to an identified historical QEMU executable',
            'none of the fake state, image patches or security bypasses was reproduced'])
    write_json(out/'reference-audit.json',audit)
    for name in ('phase12-regression.log','phase12-python-final.log','phase12-synthetic.log',
        'phase12-custom-verified.log','phase12-upstream-verified.log'):
        shutil.copyfile(ROOT/'build'/name,out/name)
    sources=['ps5lab/gs_bootstrap.py','ps5lab/gdb_remote.py','ps5lab/sony_experiment.py',
        'scripts/diagnose-gs-bootstrap.py','scripts/diagnose-gs-bootstrap.ps1','scripts/sony-experiment.py',
        'scripts/run-sony-experiment.ps1','scripts/test-gs-bootstrap.py','scripts/record-phase12.py',
        'guest/boot/gs-bootstrap-probe.asm','guest/sony/loader.asm','tests/test_gs_bootstrap.py']
    manifest=dict(base_commit='aa74437f1119238f460d45536a0d32a8e2f27d15',branch='experimental/phase3-boot',
        stable_main=subprocess.check_output(['git','rev-parse','main'],cwd=ROOT,text=True).strip(),
        qemu_sha256=qemu,qemu_backend_changed=False,sony_bytes_patched=0,security_bypass_applied=False,
        retired_sony_instructions=105,first_fault='GP(0) at ffffffff9ea9263d',
        identical_custom_upstream_history=True,architectural_defect_proven=False,
        full_sony_initialization=False,existing_python_qtest_preserved=88,python_qtest_final=91,
        native_checks=native,source_sha256={p:sha256(ROOT/p) for p in sources},selected_runs=selections)
    write_json(out/'manifest.json',manifest)
    print(json.dumps({k:v for k,v in manifest.items() if k not in ('source_sha256','selected_runs')},indent=2))


if __name__=='__main__':main()
