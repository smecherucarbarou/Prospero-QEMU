"""Read-only boot audit and original-payload experiments; no proprietary execution."""
import json
import hashlib
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import time

from .audit import REFERENCE, REFERENCE_COMMIT
from .boot import validate_profile, validate_images, inspect_image
from .boot_comparison import scan_text
from .gdb_remote import Remote, RemoteError
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json, runtime_env
from .kernel_launch import kernel_cpu_argument, snapshot_inputs

AUDIT_PATHS = ('run.sh', 'serial.log', 'wp3_boot/kernel_raw.bin', 'wp3_boot/trampoline.elf',
               'wp3_boot/trampoline.asm', 'wp3_boot/params.inc', 'wp3_boot/meta.inc', 'wp3_boot/patches.inc', 'LICENSE')


def audit_inputs():
    head = subprocess.check_output(['git', '-C', str(REFERENCE), 'rev-parse', 'HEAD'], text=True).strip()
    if head != REFERENCE_COMMIT:
        raise ValueError('Unexpected reference revision')
    files = {name: dict(bytes=(REFERENCE/name).stat().st_size, sha256=sha256(REFERENCE/name), executed=False)
             for name in AUDIT_PATHS if (REFERENCE/name).is_file()}
    pinned = {name: hashlib.sha256(subprocess.check_output(
        ['git', '-C', str(REFERENCE), 'show', f'{head}:{name}'])).hexdigest()
        for name in ('run.sh', 'wp3_boot/trampoline.elf', 'wp3_boot/trampoline.asm')}
    artifacts = []
    for name in ('research/kernel-1360/kernel-13.60-live.bin.json', 'research/kernel-1360/kernel-13.60-live.bin',
                 'research/kernel-1360/kernel-13.60-live.bin.gz', 'build/phase4/input/kernel-mapped.elf'):
        path = ROOT/name
        if path.is_file():
            artifacts.append(dict(path=name, bytes=path.stat().st_size, sha256=sha256(path), executed=False,
                permitted_use_verified=False))
    logs = scan_text((REFERENCE/'serial.log').read_text(errors='replace'))
    return dict(reference_commit=head, reference_worktree_status=subprocess.check_output(
        ['git', '-C', str(REFERENCE), 'status', '--short'], text=True), files=files, pinned_git_sha256=pinned,
        other_artifacts=artifacts, reference_qemu_sha256=None, reference_launch_identity_verified=False,
        reference_log=logs, permitted_proprietary_execution_inputs_available=False,
        limitation='No artifact-specific permitted-use attestation or complete validated cold-entry contract; no proprietary execution',
        reference_components_executed=False, proprietary_images_executed=False,
        current_qemu={name: dict(path=name, sha256=sha256(ROOT/name)) for name in
            ('build/qemu-display/qemu-system-x86_64.exe', 'build/qemu-upstream/qemu-system-x86_64.exe', 'build/qemu/qemu-system-x86_64.exe')},
        configuration_differences=[
            dict(item='identity', reference='unknown runtime executable and machine-version alias pc', custom='hash-bound QEMU 11.0.0, pc-i440fx-11.0'),
            dict(item='CPU', reference='EPYC; historical script 8 CPUs; runtime identity unpinned', custom=kernel_cpu_argument()+'; 8 CPUs in integration probe'),
            dict(item='instructions', reference='Source assumes long mode, RDMSR/WRMSR, RDTSC; substitutes platform/hypervisor instructions', custom='Original CPUID, RDMSR/WRMSR, RDTSC, SWAPGS and long-mode handoff; Phase 9 separately verifies CPL3 transitions'),
            dict(item='MSR', reference='Historical read log does not identify exact QEMU MSR policy; old custom launcher used legacy policy', custom='Coherent architectural TSC; unsupported 0x1dd raises #GP, no invented register value'),
            dict(item='FS/GS/KernelGS', reference='Source prepares fake pcpu at GS ffffffff80099000 and KernelGS zero', custom='Original FS/GS DMAP reads and explicit SWAPGS; separate Phase 8/9 per-CPU tests'),
            dict(item='memory', reference='2 GiB RAM, 1 GiB initial DMAP', custom='2 GiB RAM, explicit 1/4 GiB DMAP experiment'),
            dict(item='handoff', reference='ELF32 trampoline, 676 patch records, parameters/metadata and reconstructed state', custom='unchanged original Multiboot loader; P5LAB001 synthetic ABI'),
            dict(item='UART', reference='patched putc to debugcon 0x402, file named serial.log', custom='separate COM1, debugcon, physical Titania TX subset'),
            dict(item='interrupts', reference='source corrupts RSDP signatures; historical log still prints ACPI tables', custom='ACPI preserved; QMP/trace plus existing SMP/Alpine tests'),
            dict(item='exceptions', reference='stderr suppressed by run.sh; guest compatibility patches', custom='strict unsupported MSR faults, first-entry observation, CPU trace and bounded capture'),
            dict(item='devices', reference='default PC devices, bundled BIOS; exact runtime unverified', custom='default PC devices plus explicit Titania; query-pci/query-memory/mtree archived'),
        ])


def build_integration(mode=0, dmap_gib=4, pad_bytes=0):
    profile = json.loads((ROOT/'configs/boot/lab-dmap.json').read_text())
    profile['memory'].update(ram_mib=2048, dmap_gib=dmap_gib)
    profile['cpu']['count'] = 8
    profile['deterministic'] = False
    profile = validate_profile(profile)
    output = ROOT/f'build/integration/mode-{mode}-dmap-{dmap_gib}-bytes-{pad_bytes}'
    output.mkdir(parents=True, exist_ok=True)
    m = profile['memory']
    constants = {k.upper(): int(v) for k, v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base'] >> 39) & 511, DMAP_PDPT=(m['dmap_base'] >> 30) & 511,
                     PROBE_MODE=mode, KERNEL_BYTES=0, TOTAL_BYTES=pad_bytes)
    nasm = tool('nasm', [])
    commands = []
    for name, source in (('kernel', 'guest/integration/kernel.asm'), ('loader', 'guest/boot/loader.asm')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv = [nasm, '-Werror', '-f', 'bin', '-I', output.as_posix()+'/', str(ROOT/source), '-o', str(output/f'{name}.bin'), '-l', str(output/f'{name}.lst')]
        commands.append(argv)
        built = subprocess.run(argv, capture_output=True, timeout=30)
        (output/'build.log').write_bytes(built.stdout+built.stderr)
        if built.returncode:
            raise RuntimeError(built.stderr.decode(errors='replace'))
        if name == 'kernel':
            constants['KERNEL_BYTES'] = (output/'kernel.bin').stat().st_size
    manifest = dict(contract=profile['contract'])
    for role in ('kernel', 'loader'):
        p = output/f'{role}.bin'
        manifest[role] = dict(path=str(p), sha256=sha256(p), bytes=p.stat().st_size, provenance='original independently authored boot-dependency probe')
    write_json(output/'images.json', manifest)
    images = validate_images(profile, output/'images.json')
    write_json(output/'validated-images.json', images)
    code = (output/'kernel.bin').read_bytes()
    sites = struct.unpack_from('<3Q', code, code.index(b'P10META1')+8)
    build = dict(mode=mode, dmap_gib=dmap_gib, commands=commands, unknown_site=sites[0], tsc_write=sites[1], uart_site=sites[2],
        source_sha256={p: sha256(ROOT/p) for p in ('guest/integration/kernel.asm', 'guest/boot/loader.asm', 'ps5lab/integration.py', 'ps5lab/kernel_launch.py', 'ps5lab/gdb_remote.py')})
    write_json(output/'build.json', build)
    write_json(output/'profile.json', profile)
    return output, profile, images, build


def entry_observation(remote, session, run, images, profile):
    remote.command('qSupported:xmlRegisters=i386')
    if 'i386:x86-64' not in remote.command('qXfer:features:read:target.xml:0,1000'):
        raise RemoteError('Unexpected target ABI')
    records = []
    for role, address, base in (('loader', images['loader']['multiboot']['entry'], profile['memory']['loader_phys']),
                                ('kernel', profile['memory']['kernel_entry'], profile['memory']['kernel_va'])):
        if remote.command(f'Z1,{address:x},1') != 'OK':
            raise RemoteError('Hardware breakpoint rejected')
        stopped = remote.command('c')
        before = remote.registers(full=True)
        if not stopped.startswith(('T05','S05')) or before['rip'] != address:
            raise RemoteError('Entry breakpoint not reached')
        remote.command(f'z1,{address:x},1')
        source = Path(images[role]['path']).read_bytes()[address-base:address-base+16]
        actual = remote.memory(address, 16)
        if source != actual:
            raise RemoteError('Entry bytes differ from pinned original input')
        regs = session.qmp('human-monitor-command', {'command-line':'info registers'})
        if role == 'kernel':
            # Capture all relocated bytes before the payload has initialized.
            answer = session.qmp('human-monitor-command', {'command-line':f'pmemsave {profile["memory"]["kernel_phys"]:#x} {images[role]["bytes"]} relocated.bin'})
            if sha256(run/'relocated.bin') != images[role]['sha256']:
                raise RemoteError('Full relocated payload differs from input')
            handoff = remote.memory(profile['memory']['info_phys'], 64)
            (run/'handoff.bin').write_bytes(handoff)
            records.append(dict(role=role, before=before, hmp_registers=regs, source_bytes=source.hex(), actual_bytes=actual.hex(),
                relocated_sha256=sha256(run/'relocated.bin'), handoff_hex=handoff.hex()))
        else:
            records.append(dict(role=role, before=before, hmp_registers=regs, source_bytes=source.hex(), actual_bytes=actual.hex()))
        stop = remote.command('s')
        records[-1].update(after=remote.registers(full=True), step_stop=stop, after_bytes=remote.memory(address,16).hex())
        if records[-1]['after']['rip'] != address+1 or records[-1]['after_bytes'] != source.hex():
            raise RemoteError('First source instruction did not execute as expected')
    session.qmp('stop')
    return records


def decode_capture(raw):
    if len(raw) != 4096 or raw[:8] != b'P10BOOT1':
        raise ValueError('Invalid boot integration mailbox')
    offsets = dict(state=8, stage=16, entry_rsp=24, cr3=32, info=40, tsc_msr=0x50, tsc_rdtsc=0x58,
        unsupported_accepted=0x68, unsupported_value=0x70, vector=0x80, error=0x88, rip=0x90, cr2=0x98, fault_rsp=0xa0, cs=0xa8)
    return {**{k: struct.unpack_from('<Q', raw, v)[0] for k,v in offsets.items()},
            'vendor': raw[0x200:0x20c].decode('ascii', errors='replace'),
            'cpuid_1': list(struct.unpack_from('<3I', raw, 0x210)), 'address_widths': struct.unpack_from('<I',raw,0x220)[0]}


def verify_run(report, build, images, profile, raw, debug, serial, trace, uart):
    row = decode_capture(raw)
    entry = report['entry_observation']
    loader, kernel = entry
    m = profile['memory']
    checks = dict(loader_entry_stepped=loader['before']['rax'] & 0xffffffff == 0x2badb002 and loader['before']['rbx'] != 0
        and loader['before']['rip'] == images['loader']['multiboot']['entry'] and loader['actual_bytes'].startswith('fa')
        and loader['after']['rip'] == loader['before']['rip']+1 and loader['actual_bytes'] == loader['source_bytes'] == loader['after_bytes'],
        kernel_entry_stepped=kernel['before']['rip'] == m['kernel_entry'] and kernel['after']['rip'] == m['kernel_entry']+1
        and kernel['actual_bytes'] == kernel['source_bytes'] == kernel['after_bytes'] and kernel['actual_bytes'].startswith('90'),
        full_payload_relocated=kernel['relocated_sha256'] == images['kernel']['sha256'],
        handoff_registers=kernel['before']['rsp'] == m['stack_top'] and kernel['before']['rdi'] == m['info_phys']
        and f'CR3={m["tables_phys"]:016x}' in kernel['hmp_registers'] and 'CS64' in kernel['hmp_registers']
        and int(re.search(r'CR0=([0-9a-f]+)',kernel['hmp_registers'])[1],16) & 0x80000000 != 0
        and int(re.search(r'EFER=([0-9a-f]+)',kernel['hmp_registers'])[1],16) & 0x400 != 0,
        handoff_bytes=bytes.fromhex(kernel['handoff_hex'])[:8] == b'P5LAB001'
        and struct.unpack_from('<Q',bytes.fromhex(kernel['handoff_hex']),16)[0] == m['kernel_phys']
        and struct.unpack_from('<Q',bytes.fromhex(kernel['handoff_hex']),24)[0] == images['kernel']['bytes'],
        eight_cpu_configuration=len(report['qmp_cpus']) == 8,
        mailbox_architecture=row['entry_rsp'] == m['stack_top'] and row['cr3'] == m['tables_phys'] and row['info'] == m['info_phys']
            and row['vendor'] == 'AuthenticAMD' and row['address_widths'] & 0xffff == 0x3028,
        independent_console=serial == 'INTEGRATION:original-payload-entry\nINTEGRATION:CHECKPOINT\n'
            and serial in debug,
        no_triple_fault='Triple fault' not in trace)
    legacy = report['legacy_cpu_policy']
    mode = build['mode']
    if mode == 0 and not legacy and m['dmap_gib'] == 4:
        checks.update(tsc_coherent=row['tsc_msr'] >> 32 == row['tsc_rdtsc'] >> 32 == 0x12345678
                      and row['tsc_msr'] <= row['tsc_rdtsc'],
            uart_physical=uart == 'INTEGRATION:physical-uart-via-dmap\n' and 'ps5lab_titania_write' in trace,
            successful_original_payload=row['state'] == 1 and row['stage'] == 4 and report['exit_code'] == 33)
    elif mode == 0 and legacy:
        checks['legacy_tsc_failure_exposed'] = (row['state'] == 3 and row['stage'] == 2 and report['exit_code'] == 35
            and row['tsc_rdtsc'] >> 32 != 0x12345678 and 'index=0x00000010 policy=ignore' in trace)
    elif mode == 1 and legacy:
        checks['legacy_unsupported_zero_exposed'] = (row['state'] == 3 and row['stage'] == 2 and row['unsupported_accepted'] == 1
            and row['unsupported_value'] == 0 and report['exit_code'] == 35 and 'index=0x000001dd policy=zero' in trace)
    else:
        vec, site, cr2 = (13, build['unknown_site'], None) if mode == 1 else (14, build['uart_site'], 0xffff8e77c101010c)
        checks['expected_fault_exact'] = (row['state'] == 2 and report['exit_code'] == 35 and row['vector'] == vec
            and row['error'] == 0 and row['rip'] == site and row['cs'] == 8 and (cr2 is None or row['cr2'] == cr2)
            and f'v={vec:02x} e=0000' in trace and f'IP=0008:{site:016x}' in trace
            and row['unsupported_accepted'] == 0 and uart == '')
    return dict(passed=all(checks.values()), checks={k: bool(v) for k,v in checks.items()}, capture=row,
        genuine_proprietary_kernel_execution=False, first_instruction_scope='original independently authored payload only')


def run_integration(qemu, output, profile, images, build, legacy=False, label=''):
    run = new_run('integration-'+label)
    for name in ('images.json','validated-images.json','profile.json','build.json','layout.inc'):
        shutil.copyfile(output/name, run/name)
    snapshots = snapshot_inputs({k: v['path'] for k,v in images.items()}, {k:v['sha256'] for k,v in images.items()}, run)
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0)); listener.listen(1); listener.settimeout(15)
    cpu = 'EPYC' if legacy else kernel_cpu_argument()
    argv = ['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',cpu,'-m','2048','-smp','8',
        '-kernel',snapshots['loader'],'-initrd',snapshots['kernel'],'-display','none','-nic','none','-monitor','none',
        '-serial','file:serial.log','-chardev','file,id=dbg,path=debugcon.log','-device','isa-debugcon,iobase=0x402,chardev=dbg',
        '-device','isa-debug-exit,iobase=0xf4,iosize=4','-chardev','file,id=tx,path=titania.log','-device','ps5-titania-uart,chardev=tx',
        '-d','int,cpu_reset,guest_errors,unimp','-D','qemu-trace.log','-trace','enable=ps5lab_titania_*','-no-reboot','-S',
        '-chardev',f'socket,id=entrygdb,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:entrygdb']
    report = dict(passed=False, run_dir=str(run), legacy_cpu_policy=legacy, cpu_policy=cpu,
                  proprietary_images_executed=False, mode=build['mode'], dmap_gib=build['dmap_gib'])
    remote = None
    try:
        with QemuSession(str(Path(qemu).resolve(strict=True)), run, argv, qtest=True) as session:
            report['qmp_cpus'] = session.qmp('query-cpus-fast')
            report['pci'] = session.qmp('query-pci')
            report['memory'] = session.qmp('query-memory-size-summary')
            report['mtree'] = session.qmp('human-monitor-command', {'command-line':'info mtree'})
            connection, _ = listener.accept()
            with connection:
                remote = Remote(connection)
                report['entry_observation'] = entry_observation(remote, session, run, images, profile)
                remote.command('D')
            session.qmp('cont')
            deadline = time.monotonic()+10
            while 'INTEGRATION:CHECKPOINT' not in (run/'debugcon.log').read_text(errors='replace'):
                if session.proc.poll() is not None or time.monotonic() > deadline:
                    raise TimeoutError('Original payload did not reach a bounded checkpoint')
                if (run/'qemu-trace.log').stat().st_size > 32*1024*1024:
                    raise RuntimeError('Trace bound exceeded')
                time.sleep(.01)
            session.qmp('stop')
            raw = bytes.fromhex(session.qtest('read 0x60000 0x1000').removeprefix('0x'))
            (run/'mailbox.bin').write_bytes(raw)
            report['registers'] = session.qmp('human-monitor-command', {'command-line':'info registers -a'})
            session.qtest('writel 0x600f4 1')
            session.qmp('cont')
            report['exit_code'] = session.proc.wait(timeout=5)
        report['validation'] = verify_run(report, build, images, profile, raw,
            (run/'debugcon.log').read_text(),(run/'serial.log').read_text(),(run/'qemu-trace.log').read_text(),(run/'titania.log').read_text())
        report['passed'] = report['validation']['passed']
    except Exception as exc:
        report['error'] = f'{type(exc).__name__}: {exc}'
    finally:
        if remote is not None:
            write_json(run/'gdb-transcript.json', remote.log)
        listener.close()
    write_json(run/'report.json', report)
    return report


def run_launcher_ab(qemu):
    """Exercise both actual CLI scripts with a wholly original 65 MB payload.

    The size is only the existing launcher's input contract. Padding is zero,
    not reconstructed code. The ELF wrapper keeps the loader code unchanged.
    """
    output, _, images, _ = build_integration(pad_bytes=65224704)
    flat = (output/'loader.bin').read_bytes()
    elf = bytearray(4096+len(flat))
    elf[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH',elf,16,2,3,1,images['loader']['multiboot']['entry'],52,0,0,52,32,1,0,0,0)
    struct.pack_into('<8I',elf,52,1,4096,0x100000,0x100000,len(flat),len(flat),5,4096)
    struct.pack_into('<III',elf,128,0x1badb002,3,(-0x1badb005)&0xffffffff)
    elf[4096:] = flat
    loader = output/'loader.elf'; loader.write_bytes(elf)
    if inspect_image(loader)['kind'] != 'elf32':
        raise ValueError('Original loader ELF wrapper failed structural verification')
    record = dict(execution_authorized=True, permitted_use='Execute independently authored MIT laboratory fixture; no proprietary content',
        artifacts={role:dict(sha256=sha256(path),provenance='Original project guest source and zero padding; authored ELF32 wrapper')
                   for role,path in (('loader',loader),('kernel',output/'kernel.bin'))})
    write_json(output/'input-record.json',record)
    # Read the exact previous tracked script; never invoke the reference script.
    old = ROOT/'build/phase10-launch-kernel-before.py'
    old.write_bytes(subprocess.check_output(['git','show','258c522db86a2d8aa751586502f0a5198c53c6cf:scripts/launch-kernel.py'],cwd=ROOT))
    cases = []
    for legacy, script in ((True,old),(False,ROOT/'scripts/launch-kernel.py')):
        args = [tool('python'),str(script),'--qemu',str(Path(qemu).resolve()),'--kernel',str(output/'kernel.bin'),
            '--kernel-sha256',record['artifacts']['kernel']['sha256'],'--loader',str(loader),
            '--loader-sha256',record['artifacts']['loader']['sha256'],'--titania','--timeout','2']
        if not legacy:
            args += ['--input-record',str(output/'input-record.json')]
        result = subprocess.run(args,capture_output=True,timeout=20,env=runtime_env(),cwd=ROOT)
        if result.returncode:
            raise RuntimeError('Original-fixture launcher failed: '+result.stderr.decode(errors='replace'))
        run = Path(result.stdout.decode().strip().splitlines()[-1])
        (run/'cli-stdout.log').write_bytes(result.stdout)
        (run/'cli-stderr.log').write_bytes(result.stderr)
        launch = json.loads((run/'launch.json').read_text())
        report = json.loads((run/'report.json').read_text())
        trace = (run/'qemu-trace.log').read_text()
        uart = (run/'titania.log').read_text()
        cpu = launch['argv'][launch['argv'].index('-cpu')+1]
        checks = dict(bounded_observation=report['halt_reason'] == 'wall-clock limit' and not report['full_boot_verified'],
            exact_cpu_policy=cpu == ('EPYC' if legacy else kernel_cpu_argument()),
            expected_uart=uart == ('' if legacy else 'INTEGRATION:physical-uart-via-dmap\n'),
            unsupported_tsc_not_hidden=('index=0x00000010 policy=ignore' in trace) if legacy else 'index=0x00000010 policy=ignore' not in trace,
            original_files_unchanged=sha256(loader)==record['artifacts']['loader']['sha256'] and
                sha256(output/'kernel.bin')==record['artifacts']['kernel']['sha256'])
        if not legacy:
            checks['private_inputs_verified'] = all(sha256(path)==record['artifacts'][role]['sha256']
                and Path(path).parent==run for role,path in report['private_snapshots'].items())
        evidence = dict(passed=all(checks.values()),checks=checks,legacy=legacy,run_dir=str(run),arguments=args,
            source_script_sha256=sha256(script),input_sha256={k:v['sha256'] for k,v in record['artifacts'].items()},
            original_synthetic_code_only=True,proprietary_images_executed=False,interpretation='Bounded original-payload observation, not full OS boot')
        write_json(run/'cli-validation.json',evidence)
        cases.append(evidence)
    return cases
