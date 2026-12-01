"""Archive boot integration evidence without copying or executing proprietary images."""
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.integration import audit_inputs, verify_run
from ps5lab.kernel_launch import kernel_cpu_argument
from ps5lab.privilege import decode, verify
from ps5lab.real_os import validate_guest, validate_host_observations
from ps5lab.smp import verify_core, verify_runtime_trace, verify_negative


def main():
    out = ROOT/'evidence/phase10'
    out.mkdir(parents=True,exist_ok=True)
    read = lambda p: json.loads((ROOT/p).read_text())
    selected = {}
    current_hash = sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')
    previous = read('evidence/phase9/manifest.json')
    if current_hash != previous['qemu_after_sha256']:
        raise ValueError('This integration correction must use the unchanged verified Phase 9 QEMU')

    def archive(label, run, current=True):
        run = Path(run).resolve(strict=True)
        if not run.is_relative_to(ROOT/'runs'):
            raise ValueError('Expected owned run directory')
        if current and json.loads((run/'launch.json').read_text())['qemu_sha256'] != current_hash:
            raise ValueError('Executable identity mismatch')
        target = out/label
        target.mkdir(parents=True,exist_ok=True)
        for p in run.iterdir():
            if p.is_file() and (p.suffix in ('.json','.log','.inc','.sh') or
                    p.name.startswith(('mailbox','handoff','tables','users')) and p.suffix=='.bin'):
                shutil.copyfile(p,target/p.name)
        if (run/'guest').is_dir():
            shutil.copytree(run/'guest',target/'guest',dirs_exist_ok=True)
        selected[label] = dict(source_run=str(run),files={p.relative_to(target).as_posix():sha256(p)
            for p in target.rglob('*') if p.is_file()})

    integration = read('build/phase10-integration-suite.json')
    audit = read('build/phase10-audit.json')
    if not integration['passed'] or not integration['reference_unchanged'] or len(integration['cases'])!=5 or len(integration['cli_cases'])!=2:
        raise ValueError('Complete integration suite required')
    if audit_inputs()!=audit:
        raise ValueError('Reference or audited inputs changed after experiments')
    image_sets = []
    for i,c in enumerate(integration['cases']):
        p=Path(c['run_dir'])
        data=lambda n:json.loads((p/n).read_text())
        images=data('validated-images.json')
        if any(sha256(p/f'{role}.bin')!=images[role]['sha256'] for role in ('kernel','loader')):
            raise ValueError('Runtime input bytes do not match pinned images')
        if sha256(p/'relocated.bin')!=images['kernel']['sha256']:
            raise ValueError('Physical relocation capture differs')
        verdict=verify_run(c,data('build.json'),images,data('profile.json'),(p/'mailbox.bin').read_bytes(),
            *((p/n).read_text() for n in ('debugcon.log','serial.log','qemu-trace.log','titania.log')))
        if not verdict['passed']:
            raise ValueError('Independent boot evidence recomputation failed')
        image_sets.append({k:v['sha256'] for k,v in images.items()})
        archive('integration/'+str(i+1),p)
    if image_sets[0]!=image_sets[1] or image_sets[2]!=image_sets[3]:
        raise ValueError('CPU-policy A/B changed guest bytes')
    if image_sets[1]['kernel']!=image_sets[4]['kernel']:
        raise ValueError('DMAP experiment changed payload bytes')
    for i,c in enumerate(integration['cli_cases']):
        p=Path(c['run_dir'])
        report=json.loads((p/'report.json').read_text())
        trace=(p/'qemu-trace.log').read_text()
        uart=(p/'titania.log').read_text()
        launch=json.loads((p/'launch.json').read_text())
        args=launch['argv']
        if (not c['passed'] or not all(c['checks'].values()) or report['full_boot_verified'] or report.get('error') or
                report['halt_reason']!='wall-clock limit' or uart!=('' if i==0 else 'INTEGRATION:physical-uart-via-dmap\n')):
            raise ValueError('Actual launcher observations failed recomputation')
        if ('index=0x00000010 policy=ignore' in trace)!=(i==0):
            raise ValueError('Actual launcher TSC evidence mismatch')
        if args[args.index('-cpu')+1]!=('EPYC' if i==0 else kernel_cpu_argument()):
            raise ValueError('Actual launcher CPU policy mismatch')
        if any(sha256(args[args.index(option)+1])!=c['input_sha256'][role]
               for role,option in (('kernel','-initrd'),('loader','-kernel'))):
            raise ValueError('Actual launcher input changed')
        if i==1 and any(Path(path).parent!=p or sha256(path)!=c['input_sha256'][role]
                        for role,path in report['private_snapshots'].items()):
            raise ValueError('Actual launcher private input verification failed')
        archive('actual-cli/'+str(i+1),p)
    if integration['cli_cases'][0]['input_sha256']!=integration['cli_cases'][1]['input_sha256']:
        raise ValueError('Actual CLI A/B inputs differ')
    regression={key:read(path) for key,path in dict(os='build/phase6-suite.json',smp='build/phase8-smp-suite.json',
        boot='build/phase3-boot-suite.json',msr='build/phase7-msr-suite.json',graphics='build/graphics-suite.json',
        privilege='build/phase9-final.json',privilege_single='build/phase9-single.json').items()}
    if not all(s['passed'] for s in regression.values()) or not regression['os']['cross_boot_persistence_verified']:
        raise ValueError('Required preserved suite failed')
    for label in ('privilege','privilege_single'):
        c=regression[label]['cases'][0]; p=Path(c['run_dir'])
        snapshot=decode((p/'mailbox.bin').read_bytes(),(p/'users.bin').read_bytes())
        if not verify(snapshot,json.loads((p/'build.json').read_text()),(p/'qemu-trace.log').read_text(),c['registers'],
                      [(p/f'tables{i}.bin').read_bytes() for i in range(3)])['passed']:
            raise ValueError('Privilege evidence invalid')
        archive(label,p)
    for i,c in enumerate(regression['smp']['cases']):
        p=Path(c['run_dir'])
        if c['expected_error']:
            valid=verify_negative(c['final'],(p/'qemu-trace.log').read_text(),c['expected_error'])
        else:
            s=json.loads((p/('core-after-reset.json' if c['system_reset_verified'] else 'core-snapshot.json')).read_text())
            if not verify_core(s,s['header']['ap_id'])['passed']:
                raise ValueError('SMP core invalid')
            valid=verify_runtime_trace(c,s,(p/'qemu-trace.log').read_text(),s['header']['ap_id'],c['system_reset_verified'])
        if not valid['passed']:
            raise ValueError('SMP runtime invalid')
        archive('smp/'+str(i+1),p)
    for c in regression['os']['cases']:
        p=Path(c['run_dir']); inputs=json.loads((p/'inputs.json').read_text())
        if not validate_guest(p/'guest',inputs['config'],c['mode'],inputs['nonce'])['passed'] or not all(validate_host_observations(p,c['mode'])[0].values()):
            raise ValueError('OS evidence invalid')
        archive('os/'+c['mode'],p)
    archive('os/suite',regression['os']['run_dir'],current=False)
    for key in ('boot','msr','graphics'):
        for i,c in enumerate(regression[key]['cases']):
            archive(key+'/'+str(i+1),c['run_dir'])
    archive('boot/repeat',regression['boot']['repeat_run'])
    text=(ROOT/'build/phase10-all.log').read_text()
    native={}
    for match in re.finditer(r'(?m)^\{',text):
        try:item=json.JSONDecoder().raw_decode(text[match.start():])[0]
        except json.JSONDecodeError:continue
        if item.get('physical_polled') is False and 'run_dir' in item:
            archive('controller-passive',item['run_dir'],current=False)
        if not item.get('passed') or 'run_dir' not in item:continue
        for name,suffix in (('backend','gpu-backend'),('bridge','gpu-guest-bridge'),('queue','gpu-command-queue'),('texture','gpu-texture')):
            if Path(item['run_dir']).name.endswith(suffix):
                native[name]=item['results']['native_checks']; archive('native/'+name,item['run_dir'],current=False)
    if native!=dict(backend=171,bridge=27,queue=22,texture=22):
        raise ValueError('Native GPU evidence incomplete')
    counts=[]
    for name in ('phase10-before.log','phase10-all.log'):
        text=(ROOT/'build'/name).read_text(); match=re.search(r'Ran (\d+) tests in',text)
        if not match or '\nOK\n' not in text or 'FAILED' in text or 'skipped=' in text:
            raise ValueError('Passing unskipped baseline and final tests required')
        counts.append(int(match[1]))
    for key,suite in regression.items():write_json(out/f'{key}-suite.json',suite)
    for name in ('phase10-before.log','phase10-all.log','phase10-audit.json','phase10-integration-suite.json'):
        shutil.copyfile(ROOT/'build'/name,out/name)
    reference=ROOT/'third_party/ps5-kernel-qemu'; target=out/'reference-readonly'; target.mkdir(exist_ok=True)
    for name in ('run.sh','serial.log','LICENSE','wp3_boot/trampoline.asm'):
        shutil.copyfile(reference/name,target/Path(name).name)
    # Preserve the actual old launcher source used in the executable A/B.
    shutil.copyfile(ROOT/'build/phase10-launch-kernel-before.py',out/'launch-kernel-before.py')
    main_commit=subprocess.check_output(['git','rev-parse','main'],cwd=ROOT,text=True).strip()
    if main_commit!=previous['stable_main'] or sha256(ROOT/'build/qemu/qemu-system-x86_64.exe')!=previous['headless_preserved_sha256']:
        raise ValueError('Stable main or headless QEMU changed')
    suffixes={'.py','.asm','.inc','.json','.ps1','.sh','.patch','.c','.h','.fragment'}
    sources=[p for folder in ('ps5lab','guest','scripts','qemu-overlay','configs','tests','gpu') for p in (ROOT/folder).rglob('*') if p.is_file() and p.suffix in suffixes]
    manifest=dict(base_commit='258c522db86a2d8aa751586502f0a5198c53c6cf',branch='experimental/phase3-boot',stable_main=main_commit,
        qemu_sha256=current_hash,qemu_backend_changed=False,reference_components_executed=False,proprietary_images_executed=False,
        sony_compatibility_demonstrated=False,baseline_python_qtest=counts[0],final_python_qtest=counts[1],
        original_guest_cases=5,actual_cli_ab_cases=2,full_relocation_hash_verified=True,same_guest_bytes_cpu_policy_ab=True,
        same_payload_bytes_dmap_ab=True,reference_unchanged=True,native_checks=native,new_physical_controller_poll=False,
        host=dict(platform=platform.platform(),python=platform.python_version()),source_sha256={p.relative_to(ROOT).as_posix():sha256(p) for p in sources},selected_runs=selected,
        reference_audit_sha256=sha256(out/'phase10-audit.json'),reference_copy_sha256={p.name:sha256(p) for p in target.iterdir()},
        correction='Experimental launcher enables already-tested coherent TSC and strict MSR policy; private verified inputs and source-aligned template')
    write_json(out/'manifest.json',manifest)
    print(json.dumps(dict(evidence=str(out),tests=counts,original_guest_cases=5,actual_cli_ab_cases=2,qemu_backend_changed=False),indent=2))


if __name__=='__main__':main()
