"""Recompute privilege verdicts and archive raw, source-bound Phase 9 evidence."""
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.privilege import decode, verify, EXPECTED
from ps5lab.real_os import validate_guest, validate_host_observations
from ps5lab.smp import verify_core, verify_runtime_trace, verify_negative


def main():
    out = ROOT/'evidence/phase9'
    out.mkdir(parents=True, exist_ok=True)
    selected = {}
    read = lambda p: json.loads((ROOT/p).read_text())
    custom_hash = sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')

    def archive(label, run, current=False):
        run = Path(run).resolve(strict=True)
        if not run.is_relative_to(ROOT/'runs'):
            raise ValueError('Expected owned run directory')
        if current and json.loads((run/'launch.json').read_text())['qemu_sha256'] != custom_hash:
            raise ValueError('Current executable mismatch')
        target = out/label
        target.mkdir(parents=True, exist_ok=True)
        for p in run.iterdir():
            if p.is_file() and p.suffix in ('.json', '.log', '.inc', '.bin') and (p.suffix != '.bin' or
                    p.name.startswith(('mailbox', 'users', 'tables'))):
                shutil.copyfile(p, target/p.name)
        if (run/'guest').is_dir():
            shutil.copytree(run/'guest', target/'guest', dirs_exist_ok=True)
        selected[label] = dict(source_run=str(run), files={p.relative_to(target).as_posix(): sha256(p)
            for p in target.rglob('*') if p.is_file()})

    final = read('build/phase9-final.json')['cases'][0]
    single = read('build/phase9-single.json')['cases'][0]
    before = read('build/phase9-ab-before.json')['cases']
    if len(before) != 2 or any(c['passed'] for c in before):
        raise ValueError('Expected old-custom and clean-upstream defect reproductions')
    all_cases = [*before, final, single]
    image_hashes = []
    firmware_hashes = []
    for n, case in enumerate(all_cases):
        run = Path(case['run_dir'])
        image_hashes.append({k: json.loads((run/'images.json').read_text())[k]['sha256'] for k in ('kernel', 'loader')})
        if any(sha256(run/f'{k}.bin') != image_hashes[-1][k] for k in ('kernel', 'loader')):
            raise ValueError('Recorded guest hash differs from actual run input')
        firmware_hashes.append(json.loads((run/'launch.json').read_text())['firmware_sha256'])
        snapshot = decode((run/'mailbox.bin').read_bytes(), (run/'users.bin').read_bytes())
        if n >= 2:
            verdict = verify(snapshot, json.loads((run/'build.json').read_text()),
                (run/'qemu-trace.log').read_text(), case['registers'], [(run/f'tables{i}.bin').read_bytes() for i in range(3)])
            if not verdict['passed'] or not case['passed'] or case['exit_code'] != 33:
                raise ValueError('Privilege evidence failed independent recomputation')
        else:
            if case.get('error') or case['exit_code'] != 35 or snapshot['state'] != 3:
                raise ValueError('Defect reproduction must fail explicitly, not via harness error')
            for row in snapshot['cpus']:
                fault = row['faults'][8]
                if row['fault_count'] != 8 or (fault['vector'], fault['error'], fault['cs'], fault['rip']) != (13, 0, 0x23, 0x800000000000):
                    raise ValueError('Expected upstream IRET noncanonical fault after incorrect privilege mutation')
        archive(('ab/old-custom', 'ab/upstream', 'privilege/multi', 'privilege/single')[n], run, n >= 2)
    if not all(h == image_hashes[0] for h in image_hashes):
        raise ValueError('A/B guest bytes differ')
    if len(set(firmware_hashes)) != 1:
        raise ValueError('A/B firmware differs')
    os_suite, smp, boot, msr, graphics = [read(p) for p in (
        'build/phase6-suite.json', 'build/phase8-smp-suite.json', 'build/phase3-boot-suite.json',
        'build/phase7-msr-suite.json', 'build/graphics-suite.json')]
    if not all(s['passed'] for s in (os_suite, smp, boot, msr, graphics)) or not os_suite['cross_boot_persistence_verified']:
        raise ValueError('Required preserved suite failed')
    for case in smp['cases']:
        run = Path(case['run_dir'])
        if case['expected_error']:
            valid = verify_negative(case['final'], (run/'qemu-trace.log').read_text(), case['expected_error'])
        else:
            snapshot = json.loads((run/('core-after-reset.json' if case['system_reset_verified'] else 'core-snapshot.json')).read_text())
            if not verify_core(snapshot, snapshot['header']['ap_id'])['passed']:
                raise ValueError('SMP core invalid')
            valid = verify_runtime_trace(case, snapshot, (run/'qemu-trace.log').read_text(), snapshot['header']['ap_id'], case['system_reset_verified'])
        if not valid['passed']:
            raise ValueError('SMP evidence invalid')
        archive('smp/'+Path(case['run_dir']).name, run, True)
    for case in os_suite['cases']:
        run = Path(case['run_dir'])
        inputs = json.loads((run/'inputs.json').read_text())
        if not validate_guest(run/'guest', inputs['config'], case['mode'], inputs['nonce'])['passed'] or not all(validate_host_observations(run, case['mode'])[0].values()):
            raise ValueError('OS evidence invalid')
        archive('os/'+case['mode'], run, True)
    archive('os/suite', os_suite['run_dir'])
    for category, cases in (('boot', boot['cases']), ('msr', msr['cases']), ('graphics', graphics['cases'])):
        for i, case in enumerate(cases):
            archive(f'{category}/{i+1}', case['run_dir'], True)
    archive('boot/repeat', boot['repeat_run'], True)
    text = (ROOT/'build/phase9-all.log').read_text()
    native = {}
    for match in re.finditer(r'(?m)^\{', text):
        try:
            item = json.JSONDecoder().raw_decode(text[match.start():])[0]
        except json.JSONDecodeError:
            continue
        if item.get('physical_polled') is False and 'run_dir' in item:
            archive('controller-passive', item['run_dir'])
        if not item.get('passed') or 'run_dir' not in item:
            continue
        for name, suffix in (('backend', 'gpu-backend'), ('bridge', 'gpu-guest-bridge'), ('queue', 'gpu-command-queue'), ('texture', 'gpu-texture')):
            if Path(item['run_dir']).name.endswith(suffix):
                native[name] = item['results']['native_checks']
                archive('native/'+name, item['run_dir'])
    if native != dict(backend=171, bridge=27, queue=22, texture=22):
        raise ValueError('Native GPU evidence incomplete')
    counts = []
    for name in ('phase9-before.log', 'phase9-all.log'):
        text = (ROOT/'build'/name).read_text()
        match = re.search(r'Ran (\d+) tests in', text)
        if not match or '\nOK\n' not in text or 'FAILED' in text or 'skipped=' in text:
            raise ValueError('Complete passing Python/qtest suite required')
        counts.append(int(match[1]))
    for label in ('first', 'first-capture', 'reproduced', 'before-both', 'upstream-diagnostics', 'guest-diagnostic-clobber'):
        p = ROOT/f'build/phase9-{label}.json'
        if p.exists():
            for i, case in enumerate(json.loads(p.read_text())['cases']):
                archive(f'diagnostics/{label}-{i}', case['run_dir'])
    for name in ('phase9-before.log', 'phase9-all.log', 'phase9-upstream-build.log', 'phase9-qemu-build.log', 'phase9-qemu-build-first-error.log',
                 'phase9-ab-before.json', 'phase9-final.json', 'phase9-single.json'):
        shutil.copyfile(ROOT/'build'/name, out/name)
    for name, suite in (('os', os_suite), ('smp', smp), ('boot', boot), ('msr', msr), ('graphics', graphics)):
        write_json(out/f'{name}-suite.json', suite)
    previous = read('evidence/phase8/manifest.json')
    main_commit = subprocess.check_output(['git', 'rev-parse', 'main'], cwd=ROOT, text=True).strip()
    headless = sha256(ROOT/'build/qemu/qemu-system-x86_64.exe')
    if main_commit != previous['stable_main'] or headless != previous['headless_qemu_preserved_sha256']:
        raise ValueError('Preserved main or headless executable changed')
    if sha256(ROOT/'build/phase9-before/qemu-system-x86_64.exe') != previous['qemu_after_sha256']:
        raise ValueError('Original Phase 8 executable changed')
    upstream = ROOT/'build/qemu-upstream-src'
    if subprocess.check_output(['git', '-C', str(upstream), 'rev-parse', 'HEAD'], text=True).strip() != previous['qemu_source_commit']:
        raise ValueError('Upstream source revision differs from the pin')
    if subprocess.check_output(['git', 'branch', '--show-current'], cwd=ROOT, text=True).strip() != 'experimental/phase3-boot':
        raise ValueError('Unexpected project branch')
    if subprocess.check_output(['git', '-C', str(upstream), 'status', '--porcelain', '--untracked-files=no'], text=True).strip():
        raise ValueError('Upstream tracked sources were modified')
    suffixes = {'.py', '.asm', '.inc', '.json', '.ps1', '.sh', '.patch', '.c', '.h', '.fragment'}
    sources = [p for folder in ('ps5lab', 'guest', 'scripts', 'qemu-overlay', 'configs', 'tests', 'gpu')
               for p in (ROOT/folder).rglob('*') if p.is_file() and p.suffix in suffixes]
    manifest = dict(base_commit='31dbc61898d82a0e6de3d4933fca9b3f20c7e2f3', stable_main=main_commit,
        branch='experimental/phase3-boot', qemu_source_commit=previous['qemu_source_commit'],
        qemu_before_sha256=previous['qemu_after_sha256'], qemu_after_sha256=custom_hash,
        upstream_qemu_sha256=sha256(ROOT/'build/qemu-upstream/qemu-system-x86_64.exe'),
        qemu_iret_source_sha256=sha256(ROOT/'third_party/qemu/target/i386/tcg/seg_helper.c'),
        headless_preserved_sha256=headless, baseline_python_qtest=counts[0], final_python_qtest=counts[1],
        privilege_positive_runs=2, negative_exceptions_per_cpu=len(EXPECTED), same_guest_bytes_ab=True,
        upstream_iret_bug_reproduced=True, proprietary_images_executed=False, sony_specific_compatibility_verified=False,
        new_physical_controller_poll=False, native_checks=native,
        host=dict(platform=platform.platform(), python=platform.python_version()),
        source_sha256={p.relative_to(ROOT).as_posix(): sha256(p) for p in sources}, selected_runs=selected)
    write_json(out/'manifest.json', manifest)
    print(json.dumps(dict(evidence=str(out), tests=counts, qemu_sha256=custom_hash), indent=2))


if __name__ == '__main__':
    main()
