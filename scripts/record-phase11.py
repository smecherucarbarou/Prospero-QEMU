"""Archive authorized execution evidence; never archive complete Sony images."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.integration import audit_inputs
from ps5lab.sony_experiment import CAPTURE_HASH,verify_observation
from ps5lab.privilege import decode,verify
from ps5lab.real_os import validate_guest,validate_host_observations
from ps5lab.smp import verify_core,verify_runtime_trace,verify_negative


def main():
    out=ROOT/'evidence/phase11';out.mkdir(parents=True,exist_ok=True)
    read=lambda p:json.loads((ROOT/p).read_text())
    prior=read('evidence/phase10/manifest.json')
    if sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')!=prior['qemu_sha256']:
        raise ValueError('QEMU changed during a boot experiment')
    selected={}
    def archive(label,directory,qemu=True):
        directory=Path(directory).resolve(strict=True)
        if not directory.is_relative_to(ROOT/'runs'):raise ValueError('Expected owned run')
        if qemu and json.loads((directory/'launch.json').read_text())['qemu_sha256']!=prior['qemu_sha256']:
            raise ValueError('Regression QEMU identity differs')
        target=out/label;target.mkdir(parents=True,exist_ok=True)
        for p in directory.iterdir():
            if p.is_file() and (p.suffix in ('.json','.log','.inc','.sh') or
                p.name in ('handoff.bin','mailbox.bin','users.bin','tables0.bin','tables1.bin','tables2.bin','bootstrap-tables.bin')):
                shutil.copyfile(p,target/p.name)
        if (directory/'guest').is_dir():shutil.copytree(directory/'guest',target/'guest',dirs_exist_ok=True)
        selected[label]=dict(source_run=str(directory),files={p.relative_to(target).as_posix():sha256(p) for p in target.rglob('*') if p.is_file()})
    runs=read('build/phase11-runs.json')
    authoritative=[]
    for i,item in enumerate(runs):
        p=Path(item['run_dir']);r=json.loads((p/'report.json').read_text())
        if i in (0,1,4):
            observation=json.loads((p/'entry-observation.json').read_text())
            verdict=verify_observation(observation,r)
            if not verdict['passed'] or not r['sony_kernel_instructions_executed']:
                raise ValueError('Original instruction execution or failure could not be recomputed')
            if sha256(p/'kernel.bin')!=CAPTURE_HASH or sha256(p/'relocated-capture.bin')!=CAPTURE_HASH:
                raise ValueError('Whole original capture or relocation changed')
            if r['banner_observed'] or r['device_configuration_observed'] or r['sce_swapper_observed']:
                raise ValueError('Unexpected milestone classification')
            authoritative.append(r)
            if i in (0,1):
                import struct
                tables=(p/'bootstrap-tables.bin').read_bytes()
                u64=lambda off:struct.unpack_from('<Q',tables,off)[0]&~0x60
                if (sha256(p/'bootstrap-tables.bin')!=observation['bootstrap_tables_sha256'] or
                    u64(0)!=0x81003 or u64(511*8)!=0x82003 or u64(284*8)!=0x83003 or
                    u64(0x2000+510*8)!=0x84003 or any(u64(0x3000+(476+n)*8)!=0x84003+n*4096 for n in range(4))):
                    raise ValueError('Actual bootstrap page tables differ from the recorded mapping')
        elif i==2:
            if r['qemu_started'] or 'REFERENCE_LOADER_SECURITY_PATCH' not in r['blocked']:
                raise ValueError('Known CFI-mutating loader was not blocked')
        archive(('custom','upstream-reference-style','reference-loader-blocked','diagnostics/first-capture','custom-repeat')[i],p,qemu=False)
    if len({r['analysis']['fingerprint'] for r in authoritative})!=1:
        raise ValueError('Earliest fault was not reproducible across custom/upstream/repeat')
    if len({(r['input_sha256']['kernel'],r['input_sha256']['loader']) for r in authoritative})!=1:
        raise ValueError('Custom/upstream/repeat used different input bytes')
    current=audit_inputs()
    previous_audit=read('evidence/phase10/phase10-audit.json')
    if current['files']!=previous_audit['files'] or current['other_artifacts']!=previous_audit['other_artifacts']:
        raise ValueError('Original reference/capture artifacts changed')
    current['authorization_status']='User explicitly declared console ownership and right to execute local research artifacts in this Phase 11 chat'
    current['permitted_proprietary_execution_inputs_available']=True
    current['proprietary_images_executed']=True
    current['reference_components_executed']=False
    current['limitation']='Execution authorization recorded; reference loader rejected for CFI patch; original capture executed with incomplete nonpatching handoff'
    for item in current['other_artifacts']:
        if item['path'] in ('research/kernel-1360/kernel-13.60-live.bin','research/kernel-1360/kernel-13.60-live.bin.gz'):
            item['execution_authorization_user_declared']=True
            item['permitted_use_verified']=True
            item['authorization_basis']='Direct user ownership/right-to-use declaration; not independent legal or vendor-signature certification'
        if item['path']=='research/kernel-1360/kernel-13.60-live.bin':item['executed']=True
    write_json(out/'artifact-audit.json',current)
    firmware=read('build/phase11-firmware.json')[0]
    if not firmware['original_unchanged'] or sha256(ROOT/'firmware/PS5UPDATE.PUP')!=firmware['sha256_before']:
        raise ValueError('PUP changed')
    regress={key:read(path) for key,path in dict(os='build/phase6-suite.json',smp='build/phase8-smp-suite.json',boot='build/phase3-boot-suite.json',
        msr='build/phase7-msr-suite.json',graphics='build/graphics-suite.json',privilege='build/phase9-final.json',privilege_single='build/phase9-single.json').items()}
    if not all(s['passed'] for s in regress.values()) or not regress['os']['cross_boot_persistence_verified']:
        raise ValueError('Preserved suite failed')
    for key in ('privilege','privilege_single'):
        c=regress[key]['cases'][0];p=Path(c['run_dir'])
        if not verify(decode((p/'mailbox.bin').read_bytes(),(p/'users.bin').read_bytes()),json.loads((p/'build.json').read_text()),
            (p/'qemu-trace.log').read_text(),c['registers'],[(p/f'tables{i}.bin').read_bytes() for i in range(3)])['passed']:
            raise ValueError('Privilege evidence invalid')
        archive(key,p)
    for i,c in enumerate(regress['smp']['cases']):
        p=Path(c['run_dir'])
        if c['expected_error']:valid=verify_negative(c['final'],(p/'qemu-trace.log').read_text(),c['expected_error'])
        else:
            s=json.loads((p/('core-after-reset.json' if c['system_reset_verified'] else 'core-snapshot.json')).read_text())
            if not verify_core(s,s['header']['ap_id'])['passed']:raise ValueError('SMP core invalid')
            valid=verify_runtime_trace(c,s,(p/'qemu-trace.log').read_text(),s['header']['ap_id'],c['system_reset_verified'])
        if not valid['passed']:raise ValueError('SMP evidence invalid')
        archive('smp/'+str(i+1),p)
    for c in regress['os']['cases']:
        p=Path(c['run_dir']);inputs=json.loads((p/'inputs.json').read_text())
        if not validate_guest(p/'guest',inputs['config'],c['mode'],inputs['nonce'])['passed'] or not all(validate_host_observations(p,c['mode'])[0].values()):
            raise ValueError('OS evidence invalid')
        archive('os/'+c['mode'],p)
    archive('os/suite',regress['os']['run_dir'],False)
    for key in ('boot','msr','graphics'):
        for i,c in enumerate(regress[key]['cases']):archive(key+'/'+str(i+1),c['run_dir'])
    archive('boot/repeat',regress['boot']['repeat_run'])
    text=(ROOT/'build/phase11-all.log').read_text();native={}
    for match in re.finditer(r'(?m)^\{',text):
        try:item=json.JSONDecoder().raw_decode(text[match.start():])[0]
        except json.JSONDecodeError:continue
        if item.get('physical_polled') is False and 'run_dir' in item:archive('controller-passive',item['run_dir'],False)
        if not item.get('passed') or 'run_dir' not in item:continue
        for name,suffix in (('backend','gpu-backend'),('bridge','gpu-guest-bridge'),('queue','gpu-command-queue'),('texture','gpu-texture')):
            if Path(item['run_dir']).name.endswith(suffix):native[name]=item['results']['native_checks'];archive('native/'+name,item['run_dir'],False)
    if native!=dict(backend=171,bridge=27,queue=22,texture=22):raise ValueError('GPU regressions incomplete')
    counts=[]
    for name in ('phase11-before.log','phase11-all.log'):
        text=(ROOT/'build'/name).read_text();match=re.search(r'Ran (\d+) tests in',text)
        if not match or '\nOK\n' not in text or 'FAILED' in text or 'skipped=' in text:raise ValueError('Passing unskipped baseline/final required')
        counts.append(int(match[1]))
    for key,suite in regress.items():write_json(out/f'{key}-suite.json',suite)
    for name in ('phase11-before.log','phase11-all.log','phase11-firmware.json','phase11-firmware.log','phase11-loader-review.json',
                 'phase11-fault-disassembly.log','phase11-runs.json','phase11-custom-final.log','phase11-reference-final.log','phase11-reference-blocked-final.log'):
        shutil.copyfile(ROOT/'build'/name,out/name)
    shutil.copyfile(ROOT/'build/phase11-authorization.json',out/'authorization.json')
    shutil.copyfile(ROOT/'guest/sony/loader.asm',out/'loader-source.asm')
    shutil.copyfile(ROOT/'build/phase11/loader/build.json',out/'loader-build-current.json')
    main_commit=subprocess.check_output(['git','rev-parse','main'],cwd=ROOT,text=True).strip()
    if main_commit!=prior['stable_main']:raise ValueError('Stable main changed')
    suffixes={'.py','.asm','.inc','.json','.ps1','.sh','.patch','.c','.h','.fragment'}
    sources=[p for folder in ('ps5lab','guest','scripts','qemu-overlay','configs','tests','gpu') for p in (ROOT/folder).rglob('*') if p.is_file() and p.suffix in suffixes]
    manifest=dict(base_commit='006709e4a19cd65e63b37a2a76967e44abf497d3',stable_main=main_commit,branch='experimental/phase3-boot',
        qemu_source_commit=subprocess.check_output(['git','-C',str(ROOT/'third_party/qemu'),'rev-parse','HEAD'],text=True).strip(),
        qemu_backend_changed=False,qemu_sha256=prior['qemu_sha256'],kernel_capture_sha256=CAPTURE_HASH,authorization_source='Direct user declaration in Phase 11',
        actual_sony_capture_instructions_executed=True,full_os_boot_verified=False,reference_historical_boot_reproduced=False,
        reference_cfi_patcher_executed=False,security_bypass_applied=False,kernel_bytes_patched=0,firmware_decrypted=False,
        baseline_python_qtest=counts[0],final_python_qtest=counts[1],native_checks=native,failure_fingerprint=authoritative[0]['analysis']['fingerprint'],
        same_capture_and_loader_custom_upstream=True,reference_files_preserved=True,whole_proprietary_images_archived=False,new_physical_controller_poll=False,
        source_sha256={p.relative_to(ROOT).as_posix():sha256(p) for p in sources},selected_runs=selected)
    write_json(out/'manifest.json',manifest)
    print(json.dumps(dict(evidence=str(out),sony_instructions_verified=True,full_boot=False,tests=counts,failure_fingerprint=manifest['failure_fingerprint']),indent=2))


if __name__=='__main__':main()
