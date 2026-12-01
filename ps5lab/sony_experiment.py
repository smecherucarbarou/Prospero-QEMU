"""Authorized local capture execution with an original, nonpatching loader.

No downloads, decryption, reconstruction, guest byte patches, or bypasses.
The legacy reference loader is explicitly rejected: it patches CFI to RET.
"""
import hashlib
import json
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import threading
import time

from .boot import inspect_image, analyze_boot
from .gdb_remote import Remote, RemoteError
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json
from .integration import audit_inputs
from .kernel_launch import kernel_cpu_argument, snapshot_inputs, validate_input_record

CAPTURE_HASH='c3f745e25dc25ee7afef89eb418b295b6334bbefe8aa17e6886483c35d78cddd'
CAPTURE_BYTES=103546880
PHYS=0x1e3f0000
VA=0xffffffff9e3f0000
ENTRY=0xffffffff9e642a90
MSR_SITE=0xffffffff9ebe1975
CFI_SITE=0xffffffff9e83f8c0
REFERENCE_LOADER_HASH='4969dd7709136d60bb12db15c9ca586d511b8245735fe3800c2dcf19c98600da'


def build_loader():
    out=ROOT/'build/phase11/loader'; out.mkdir(parents=True,exist_ok=True)
    constants=dict(LOADER_PHYS=0x100000,KERNEL_PHYS=PHYS,KERNEL_VA=VA,KERNEL_ENTRY=ENTRY,
        KERNEL_BYTES=CAPTURE_BYTES,TABLES_PHYS=0x80000,INFO_PHYS=0x90000,STACK_TOP=0x98000,
        RAM_MIB=2048,DMAP_BASE=0xffff8e7700000000,DMAP_GIB=4,DMAP_PML4=284,DMAP_PDPT=476,
        UART_READONLY=0,MODULEP_PHYS=PHYS+CAPTURE_BYTES)
    (out/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
    args=[tool('nasm',[]),'-Werror','-f','bin','-I',out.as_posix()+'/',
          str(ROOT/'guest/sony/loader.asm'),'-o',str(out/'loader.bin'),'-l',str(out/'loader.lst')]
    result=subprocess.run(args,capture_output=True,timeout=30)
    (out/'build.log').write_bytes(result.stdout+result.stderr)
    if result.returncode:raise ValueError(result.stderr.decode(errors='replace'))
    write_json(out/'build.json',dict(arguments=args,source_sha256=sha256(ROOT/'guest/sony/loader.asm'),
        loader_sha256=sha256(out/'loader.bin'),kernel_bytes_patched=0,bootstrap_gs='none',
        handoff='Minimal, incomplete experiment; stack modulep/physfree, empty metadata/params, no fake pcpu'))
    return out/'loader.bin'


def preflight(mode,qemu,kernel,loader,authorization):
    qemu=Path(qemu).resolve(strict=True); kernel=Path(kernel).resolve(strict=True); loader=Path(loader).resolve(strict=True)
    hashes={k:sha256(p) for k,p in (('qemu',qemu),('kernel',kernel),('loader',loader))}
    if hashes['loader']==REFERENCE_LOADER_HASH:
        raise ValueError('REFERENCE_LOADER_SECURITY_PATCH: existing trampoline applies cfi_check_fail->RET; not executed under the no-bypass constraint')
    if hashes['kernel']!=CAPTURE_HASH or kernel.stat().st_size!=CAPTURE_BYTES:
        raise ValueError('UNREVIEWED_KERNEL: only the exact original existing capture is allowed; reconstructed/patched images and PUP are not executed')
    trusted=build_loader()
    if hashes['loader']!=sha256(trusted):
        raise ValueError('UNREVIEWED_LOADER: only the source-built nonpatching loader is allowed')
    record=validate_input_record(authorization,{'kernel':kernel,'loader':loader})
    return dict(mode=mode,qemu=str(qemu),kernel=str(kernel),loader=str(loader),sha256=hashes,
                authorization=record,authorization_sha256=sha256(authorization),kernel_image=inspect_image(kernel),loader_image=inspect_image(loader))


def observe(remote,session,run,inputs,bootstrap_trace=False):
    report=dict(kernel_entry_reached=False,original_instructions_verified=False,steps=[])
    remote.command('qSupported:xmlRegisters=i386')
    if 'i386:x86-64' not in remote.command('qXfer:features:read:target.xml:0,1000'):
        raise RemoteError('Unexpected target ABI')
    history = dict(method='Read-only RSP, hardware breakpoints, passive one-instruction TB CPU log', snapshots=[])
    def snapshot(label):
        state = dict(label=label, registers=remote.architectural_registers(),
            monitor=session.qmp('human-monitor-command',{'command-line':'info registers'}))
        if state['registers']['cr0'] & (1<<31):
            if state['registers']['cr3']!=0x80000:raise RemoteError('Unexpected diagnostic CR3')
            filename='tables-'+label+'.bin'
            session.qmp('human-monitor-command',{'command-line':f'pmemsave 0x80000 45056 {filename}'})
            state['page_tables']=dict(file=filename,sha256=sha256(run/filename))
        else:
            state['page_tables']=dict(paging_enabled=False)
        history['snapshots'].append(state)
        write_json(run/'bootstrap-history.json',history)
        return state
    def stop_at(address):
        if remote.command(f'Z1,{address:x},1')!='OK':raise RemoteError('Hardware breakpoint rejected')
        stop=remote.command('c'); regs=remote.registers(full=True)
        if not stop.startswith(('T05','S05')) or regs['rip']!=address:raise RemoteError('Entry not reached')
        remote.command(f'z1,{address:x},1')
        return regs
    loader_entry=inputs['loader_image']['multiboot']['entry']
    regs=stop_at(loader_entry)
    expected=Path(inputs['loader']).read_bytes()[loader_entry-0x100000:loader_entry-0x100000+16]
    if remote.memory(loader_entry,16)!=expected or regs['rax']&0xffffffff!=0x2badb002:
        raise RemoteError('Multiboot entry verification failed')
    report['loader_entry']=regs
    if bootstrap_trace: snapshot('loader-entry')
    report['loader_registers']=session.qmp('human-monitor-command',{'command-line':'info registers'})
    remote.command('s'); report['loader_after_first_instruction']=remote.registers(full=True)
    if report['loader_after_first_instruction']['rip']!=loader_entry+1:raise RemoteError('Loader first instruction not retired')
    regs=stop_at(ENTRY)
    if bootstrap_trace: snapshot('kernel-handoff')
    report.update(kernel_entry_reached=True,kernel_entry=regs,
        kernel_registers=session.qmp('human-monitor-command',{'command-line':'info registers'}))
    session.qmp('human-monitor-command',{'command-line':'pmemsave 0x80000 45056 bootstrap-tables.bin'})
    report['bootstrap_tables_sha256']=sha256(run/'bootstrap-tables.bin')
    session.qmp('human-monitor-command',{'command-line':f'pmemsave {PHYS:#x} {CAPTURE_BYTES} relocated-capture.bin'})
    report['relocated_capture_sha256']=sha256(run/'relocated-capture.bin')
    if report['relocated_capture_sha256']!=CAPTURE_HASH:raise RemoteError('Relocation changed original kernel bytes')
    report['entry_stack_hex']=remote.memory(regs['rsp'],16).hex()
    report['physical_zero_qword_hex']=remote.memory(0,8).hex()
    report['bda_before']=remote.memory(0x472,2).hex()
    if bootstrap_trace:
        history['handoff_memory']={f'{address:016x}':remote.memory(address,size).hex()
            for address,size in ((0,16),(0x9bf4c,16),(0x9b6f4,8),
                (0xffffffffa199b098,8),(0xffffffffa1d0c310,8),(0xffffffffa1fb8f00,32))}
    logging='in_asm,int,cpu_reset,guest_errors,unimp'
    if bootstrap_trace: logging+=',cpu,exec,nochain'
    session.qmp('human-monitor-command',{'command-line':'log '+logging})
    with Path(inputs['kernel']).open('rb') as source:
        for _ in range(9):
            if bootstrap_trace: snapshot('before-original-step-'+str(len(report['steps'])+1))
            before=remote.registers(full=True); offset=before['rip']-VA
            if not 0<=offset<0xcc0000-16:raise RemoteError('Single-step left verified capture text')
            source.seek(offset); expected=source.read(16)
            if remote.memory(before['rip'],16)!=expected:raise RemoteError('Original instruction bytes changed')
            stopped=remote.command('s'); after=remote.registers(full=True)
            if not stopped.startswith(('T05','S05')):raise RemoteError('Unexpected single-step signal')
            report['steps'].append(dict(before=before,after=after,source_bytes_hex=expected.hex(),source_bytes_match=True))
    report['bda_after']=remote.memory(0x472,2).hex()
    report['original_instructions_verified']=(report['bda_before']=='0000' and report['bda_after']=='3412'
        and len(report['steps'])==9 and all(a['after']['rip']==b['before']['rip'] for a,b in zip(report['steps'],report['steps'][1:])))
    write_json(run/'entry-observation.json',report)
    if bootstrap_trace:
        # Observe the suspected producer, then its consumer. No state is changed
        # to advance the kernel and no software breakpoints are used.
        stop_at(0xffffffff9ea92634)
        snapshot('before-gs-load')
        history['producer_memory']={f'{address:016x}':remote.memory(address,size).hex()
            for address,size in ((0,16),(0xffffffffa199b098,8),
                (0xffffffffa1d0c310,8),(0xffffffffa1fb8f00,32),(0xffff8e7745201a40,16))}
        history['gs_operand_hex']=remote.memory(0,8).hex()
        history['gs_load_bytes_hex']=remote.memory(0xffffffff9ea92634,9).hex()
        if history['gs_load_bytes_hex']!='65488b042500000000':
            raise RemoteError('Unexpected GS producer instruction')
        remote.command('s')
        state=snapshot('before-failing-inc')
        if state['registers']['rip']!=0xffffffff9ea9263d:
            raise RemoteError('GS producer did not reach original consumer')
        session.qmp('human-monitor-command',{'command-line':'pmemsave 0 4096 physical-zero.bin'})
        session.qmp('human-monitor-command',{'command-line':'pmemsave 0x80000 45056 fault-tables.bin'})
        history['fault_tables_sha256']=sha256(run/'fault-tables.bin')
        write_json(run/'bootstrap-history.json',history)
    for address in (MSR_SITE,CFI_SITE):
        if remote.command(f'Z1,{address:x},1')!='OK':raise RemoteError('Diagnostic breakpoint rejected')
    stopped=remote.command('c'); regs=remote.registers(full=True)
    natural_stop=not stopped.startswith(('T05','S05')) and session.qmp('query-status')['status']=='shutdown'
    if not natural_stop and regs['rip'] not in (MSR_SITE,CFI_SITE):
        raise RemoteError('Unexpected diagnostic stop without a confirmed CPU exception/shutdown')
    for address in (MSR_SITE,CFI_SITE):remote.command(f'z1,{address:x},1')
    with Path(inputs['kernel']).open('rb') as source:
        source.seek(regs['rip']-VA); expected=source.read(16)
    actual=remote.memory(regs['rip'],16)
    if actual!=expected:raise RemoteError('Diagnostic source bytes changed')
    report['diagnostic']=dict(registers=regs,source_bytes_hex=expected.hex(),source_bytes_match=True,
        caller_return=int.from_bytes(remote.memory(regs['rsp'],8),'little'),
        stop_packet=stopped,
        kind='natural-exception-stop' if natural_stop else ('unsupported-msr-boundary' if regs['rip']==MSR_SITE else 'original-cfi-failure-entry'))
    if bootstrap_trace: snapshot('exception-shutdown')
    write_json(run/'entry-observation.json',report)
    session.qmp('stop')
    return report


def run_experiment(mode,qemu,kernel,loader,authorization,timeout=10,inspect_only=False,bootstrap_trace=False):
    started=time.monotonic()
    run=new_run('sony-'+mode.lower())
    report=dict(run_dir=str(run),mode=mode,qemu_started=False,reference_historical_reproduction=False,
        sony_kernel_instructions_executed=False,full_os_boot_verified=False,security_bypass_applied=False,
        kernel_bytes_patched=0,stop_reason=None,timeout_seconds=timeout,timeout_reached=False)
    remote=None; listener=None; connection=None; watchdog=None; session=None
    before=audit_inputs()
    try:
        report['selected_inputs']={role:dict(path=str(Path(path).resolve(strict=True)),sha256=sha256(path))
            for role,path in (('qemu',qemu),('kernel',kernel),('loader',loader))}
        inputs=preflight(mode,qemu,kernel,loader,authorization)
        write_json(run/'inputs.json',inputs)
        report['input_sha256']=inputs['sha256']
        if inspect_only:
            report['stop_reason']='preflight-only'
        else:
            paths=snapshot_inputs({'kernel':kernel,'loader':loader},inputs['sha256'],run)
            for name in ('build.json','layout.inc'):
                shutil.copyfile(ROOT/'build/phase11/loader'/name,run/name)
            listener=socket.socket(); listener.bind(('127.0.0.1',0)); listener.listen(1); listener.settimeout(15)
            cpu=kernel_cpu_argument() if mode=='Custom' else 'EPYC'
            accel='tcg,thread=single'+(',one-insn-per-tb=on' if bootstrap_trace else '')
            args=['-machine','pc-i440fx-11.0','-accel',accel,'-cpu',cpu,'-m','2048','-smp','8',
                '-kernel',paths['loader'],'-initrd',paths['kernel'],'-display','none','-nic','none','-monitor','none',
                '-serial','file:serial.log','-chardev','file,id=dbg,path=debugcon.log','-device','isa-debugcon,iobase=0x402,chardev=dbg',
                '-d','int,cpu_reset,guest_errors,unimp','-D','qemu-trace.log','-no-reboot','-no-shutdown','-S',
                '-chardev',f'socket,id=entrygdb,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:entrygdb']
            if mode=='Custom':args+=['-chardev','file,id=tx,path=titania.log','-device','ps5-titania-uart,chardev=tx','-trace','enable=ps5lab_titania_*']
            with QemuSession(inputs['qemu'],run,args) as session:
                report['qemu_started']=True
                def expire_owned_process():
                    if session.proc.poll() is None:
                        report['timeout_reached']=True
                        session.proc.terminate()
                watchdog=threading.Timer(timeout,expire_owned_process)
                watchdog.daemon=True; watchdog.start()
                report['qemu_version']=session.greeting
                report['cpus']=session.qmp('query-cpus-fast')
                report['mtree']=session.qmp('human-monitor-command',{'command-line':'info mtree'})
                connection,_=listener.accept()
                try:
                    # Keep RSP connected until QMP quit, including diagnostic
                    # stops. A debugger disconnect must never resume a legacy
                    # unsupported-MSR path outside our observation boundary.
                    remote=Remote(connection)
                    observation=observe(remote,session,run,inputs,bootstrap_trace)
                    report['sony_kernel_instructions_executed']=observation['original_instructions_verified']
                    frontier=observation['diagnostic']['kind']
                    if frontier=='natural-exception-stop':
                        report['stop_reason']='architectural-exception-and-triple-fault'
                    elif mode=='Reference' or frontier=='original-cfi-failure-entry':
                        report['stop_reason']='diagnostic-stop-before-unsupported-msr' if frontier=='unsupported-msr-boundary' else 'original-cfi-failure-entry-no-bypass'
                    else:
                        remote.command('D')
                        session.qmp('cont'); deadline=time.monotonic()+timeout
                        while time.monotonic()<deadline:
                            trace=(run/'qemu-trace.log').read_text(errors='replace')
                            if re.search(r'v=0d e=0000[^\n]*IP=[0-9a-f]+:ffffffff9ebe1975',trace):
                                report['stop_reason']='architectural-gp-at-unsupported-msr';break
                            if (run/'qemu-trace.log').stat().st_size>32*1024*1024:
                                report['stop_reason']='trace-limit';break
                            if session.qmp('query-status')['status']=='shutdown':
                                report['stop_reason']='guest-reset-or-shutdown';break
                            time.sleep(.01)
                        else:report['stop_reason']='timeout'
                except Exception as exc:
                    report['observer_diagnostic']=f'{type(exc).__name__}: {exc}'
                    report['stop_reason']='observer-stopped'
                session.qmp('stop')
                report['final_status']=session.qmp('query-status')
                report['registers']=session.qmp('human-monitor-command',{'command-line':'info registers -a'})
                session.qmp('quit')
                report['qemu_exit_code']=session.proc.wait(timeout=5)
    except (ValueError,OSError,RuntimeError) as exc:
        if report['qemu_started']:
            report['execution_error']=str(exc)
            report['stop_reason']='timeout' if report['timeout_reached'] else 'execution-capture-error'
        else:
            report['blocked']=str(exc);report['stop_reason']='preflight-blocked'
    finally:
        if watchdog is not None:watchdog.cancel()
        if session is not None and session.proc is not None:
            report['qemu_exit_code']=session.proc.poll()
        if connection is not None:connection.close()
        if listener is not None:listener.close()
        if remote is not None:write_json(run/'gdb-transcript.json',remote.log)
    observation_path=run/'entry-observation.json'
    if observation_path.exists():
        observation=json.loads(observation_path.read_text())
        report['sony_kernel_instructions_executed']=observation['original_instructions_verified']
    trace=(run/'qemu-trace.log').read_text(errors='replace') if (run/'qemu-trace.log').exists() else ''
    debug=(run/'debugcon.log').read_text(errors='replace') if (run/'debugcon.log').exists() else ''
    report['analysis']=analyze_boot(debug,trace,report.get('qemu_exit_code'),report['stop_reason'])
    report['banner_observed']='SIE CONFIDENTIAL' in debug
    report['device_configuration_observed']='Device configuration finished.' in debug
    report['sce_swapper_observed']='SceSwapper has nonsleeping lock' in debug
    report['reference_and_original_inputs_unchanged']=before==audit_inputs()
    report['elapsed_wall_seconds']=round(time.monotonic()-started,3)
    write_json(run/'report.json',report)
    return report


def verify_observation(observation,report):
    steps=observation.get('steps',[])
    fault=report.get('analysis',{}).get('first_fault') or {}
    diagnostic=observation.get('diagnostic',{})
    regs=diagnostic.get('registers',{})
    checks=dict(
        original_full_capture=observation.get('relocated_capture_sha256')==CAPTURE_HASH,
        kernel_entry=observation.get('kernel_entry',{}).get('rip')==ENTRY,
        loader_execution=observation.get('loader_after_first_instruction',{}).get('rip')==
            observation.get('loader_entry',{}).get('rip',0)+1,
        nine_original_steps=len(steps)==9 and all(s.get('source_bytes_match') is True and len(bytes.fromhex(s['source_bytes_hex']))==16 for s in steps)
            and all(a['after']['rip']==b['before']['rip'] for a,b in zip(steps,steps[1:])),
        first_instruction=bool(steps) and steps[0]['before']['rip']==ENTRY and steps[0]['source_bytes_hex'].startswith('66c70425720400003412'),
        visible_memory_effect=observation.get('bda_before')=='0000' and observation.get('bda_after')=='3412',
        no_guest_patch=report.get('kernel_bytes_patched')==0 and report.get('security_bypass_applied') is False,
        original_files_preserved=report.get('reference_and_original_inputs_unchanged') is True,
        no_false_os_claim=report.get('full_os_boot_verified') is False,
        exact_failure=fault.get('vector')==13 and fault.get('error')==0 and fault.get('rip')==0xffffffff9ea9263d
            and fault.get('gs_base')==0 and fault.get('cr2')==0 and diagnostic.get('source_bytes_match') is True
            and diagnostic.get('source_bytes_hex','').startswith('ff807c040000'),
        bios_pointer_explains_fault=regs.get('rax')==int.from_bytes(bytes.fromhex(observation.get('physical_zero_qword_hex','')),'little')==0xf000ff53f000ff53,
        natural_stop=diagnostic.get('kind')=='natural-exception-stop' and report.get('final_status',{}).get('status')=='shutdown',
        no_banner_or_device_progress=not report.get('banner_observed') and not report.get('device_configuration_observed') and not report.get('sce_swapper_observed'))
    return dict(passed=all(checks.values()),checks={k:bool(v) for k,v in checks.items()},scope='Original capture instructions executed; incomplete handoff caused a real boot failure, not full OS boot')
