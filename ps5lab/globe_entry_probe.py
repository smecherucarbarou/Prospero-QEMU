"""One explicitly authorized, four-instruction synthetic Sony entry experiment.

The next instruction consumes an unknown original loader argument and is NEVER
executed. Page tables/stack/CPU state belong to the laboratory, not Sony's ABI.
"""
import hashlib
import json
import re
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path

from .elf_contract import inspect_elf64, staging_plan
from .gdb_remote import Remote, RemoteError
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json
from .kernel_launch import kernel_cpu_argument, validate_input_record

KERNEL=ROOT/'research/Prototype Globe PS5 Devkit Files/extracted/700_t_manu_kernel.elf'
EXPECTED='8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e'
ENTRY=0xffffffff80450280
FRONTIER=ENTRY+0x10
TABLES=0x200000
STACK=0x70000
TOP=0x71000
NX=1<<63
OUT=ROOT/'evidence/prototype-700-entry'
STEP_BYTES=('66c70425720400003412','6a02','9d','4889e5')


def make_tables(plan,loader_bytes):
    pages=[bytearray(4096)];mapping={}
    def allocate():
        pages.append(bytearray(4096));return TABLES+(len(pages)-1)*4096
    def map_page(va,pa,writable,executable,role):
        if va%4096 or pa%4096 or va in mapping:raise ValueError('Ambiguous/unaligned mapping')
        current=TABLES
        for shift in (39,30,21):
            index=(va>>shift)&511;page=pages[(current-TABLES)//4096]
            value=struct.unpack_from('<Q',page,index*8)[0]
            if not value:
                value=allocate()|3;struct.pack_into('<Q',page,index*8,value)
            current=value&0x000ffffffffff000
        flags=1|(2 if writable else 0)|(0 if executable else NX)
        struct.pack_into('<Q',pages[(current-TABLES)//4096],((va>>12)&511)*8,pa|flags)
        mapping[va]=dict(pa=pa,writable=writable,executable=executable,role=role)
    map_page(0,0,True,False,'Synthetic low-memory write observation')
    map_page(STACK,STACK,True,False,'Anonymous laboratory stack; no Sony arguments')
    for offset in range(0,loader_bytes,4096):map_page(0x100000+offset,0x100000+offset,False,True,'Source-built mode transition and fail-stop IDT')
    for s in plan['segments']:
        for offset in range(0,s['memory_bytes'],4096):
            map_page(s['link_vaddr']+offset,s['staging_physical']+offset,
                     'W' in s['permissions'],'X' in s['permissions'],f"PT_LOAD {s['index']}")
    if TOP in mapping or 0x9b000 in mapping:raise ValueError('Unknown loader data must remain unmapped')
    return b''.join(pages),mapping


def walk(blob,va):
    current=TABLES;steps=[]
    for shift in (39,30,21,12):
        offset=current-TABLES+((va>>shift)&511)*8
        if not 0<=offset<=len(blob)-8:raise ValueError('Page walker outside laboratory tables')
        value=struct.unpack_from('<Q',blob,offset)[0];steps.append(dict(level=shift,entry=value))
        if not value&1:return dict(present=False,steps=steps)
        if value&128:raise ValueError('Unexpected large page')
        current=value&0x000ffffffffff000
    return dict(present=True,physical=current+(va&4095),steps=steps)


def prepare():
    before=dict(bytes=KERNEL.stat().st_size,mtime_ns=KERNEL.stat().st_mtime_ns,sha256=sha256(KERNEL))
    if before['bytes']!=54664635 or before['sha256']!=EXPECTED:raise ValueError('Kernel identity differs')
    contract=inspect_elf64(KERNEL);plan=staging_plan(contract)
    prefix=bytes.fromhex(contract['entry_prefix_hex'])
    if contract['entry']!=ENTRY or not prefix.startswith(bytes.fromhex(''.join(STEP_BYTES)+'8b7d04')):
        raise ValueError('Audited four-instruction frontier differs')
    build=ROOT/'build/prototype700-entry';build.mkdir(parents=True,exist_ok=True)
    source=ROOT/'guest/sony/globe-entry-probe.asm';loader=build/'loader.bin'
    nasm=tool('nasm',[])
    result=subprocess.run([nasm,'-Werror','-f','bin',str(source),'-o',str(loader),'-l',str(build/'loader.lst')],capture_output=True,timeout=15)
    (build/'build.log').write_bytes(result.stdout+result.stderr)
    if result.returncode:raise ValueError(result.stderr.decode(errors='replace'))
    raw=loader.read_bytes();long_mode,trap,idt,end=struct.unpack_from('<4Q',raw,32)
    if not all(0x100000<=v<=0x100000+len(raw) for v in (long_mode,trap,idt,end)) or end!=0x100000+len(raw):
        raise ValueError('Invalid source-built observer metadata')
    blob,mapping=make_tables(plan,len(raw));(build/'tables.bin').write_bytes(blob)
    for s in plan['segments']:
        if walk(blob,s['link_vaddr'])['physical']!=s['staging_physical']:raise ValueError('Incorrect segment translation')
    if walk(blob,TOP+4)['present'] or not walk(blob,TOP-8)['present']:raise ValueError('Unsafe stack/argument frontier')
    handoff=dict(schema='ps5lab-globe-synthetic-handoff-v1',entry=ENTRY,frontier=FRONTIER,
        stack=dict(mapped_start=STACK,mapped_end_exclusive=TOP,rsp=TOP,argument_page_present=False,
                   boot_arguments_supplied=False,initial_contents='Laboratory stack: loader PUSH 2/POPFQ leaves qword 2 at RSP-8; other bytes not assumed; no Sony metadata'),
        cr0=0x80010033,cr3=TABLES,cr4=0x20,efer_expected_after_long_mode=0xd00,
        selectors=dict(cs=8,ss=16,ds=16,es=16,fs=0,gs=0),fs_base=0,gs_base=0,kernel_gs_base=0,
        gprs='All zero except RSP; RIP enters through a source-built jump, no debugger register writes',rflags=2,
        page_tables=dict(physical=TABLES,bytes=len(blob),sha256=hashlib.sha256(blob).hexdigest(),
            flags='4 KiB pages; CR0.WP=1, EFER.NXE=1; PT_LOAD permissions applied; A/D bits may change',
            partial_last_page='Normal hardware page rounding only; ELF sizes and contents are not expanded'),
        low_memory_baseline=dict(address=0x472,bytes=2,value=0,role='Synthetic observable target for first original store'),
        original_low_memory_metadata='0x9b000 page and all other unknown low-memory inputs unmapped',
        fail_stop_idt=dict(base=idt,gate_count=32,handler=trap,behavior='Stop on first exception; no recovery or IRET'),
        segment_mapping=plan,loader_sha256=sha256(loader),loader_source_sha256=sha256(source),nasm_sha256=sha256(nasm),
        relocations_applied=False,uncovered_relocation_targets=contract['invalid_relocation_target_count'],
        original_header_changed=False,sony_parameters_authenticated=False)
    return before,loader,blob,mapping,handoff


def run_once():
    before,loader,tables,mapping,handoff=prepare()
    OUT.mkdir(parents=True,exist_ok=True)
    # Durable receipt prevents an accidental second experiment or automatic retry.
    receipt=OUT/'attempt-claimed.json'
    with receipt.open('x',encoding='utf-8') as f:
        json.dump(dict(kernel_sha256=EXPECTED,scope='Exactly one QEMU process, first instruction then at most three more; stop before unknown boot argument'),f)
    run=new_run('globe700-single-entry-attempt');qemu=ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    report=dict(schema='ps5lab-globe-entry-attempt-v1',run_dir=str(run),kernel_sha256=EXPECTED,
        qemu_sha256=sha256(qemu),verified_instruction_count=0,steps=[],snapshots=[],timeout_seconds=15,
        timeout_reached=False,trace_limit_reached=False,qemu_process_count=0,first_instruction_executed=False,
        initialization_function_reached=False,full_sony_boot=False,kernel_bytes_patched=0,
        security_checks_bypassed=False,stop_reason='not-started')
    write_json(run/'handoff.json',handoff);(run/'tables.bin').write_bytes(tables)
    loader_copy=run/'loader.bin';loader_copy.write_bytes(loader.read_bytes())
    record=dict(execution_authorized=True,permitted_use='User explicitly requests one bounded TCG kernel-entry attempt, single-step first instruction, stop at unknown dependency',
        artifacts=dict(kernel=dict(sha256=EXPECTED,provenance='Exact user-supplied local Globe ELF; archive source authenticity unverified'),
            loader=dict(sha256=sha256(loader_copy),provenance='Independently source-built laboratory mode-transition probe; all synthetic state documented in handoff.json')))
    write_json(run/'authorization.json',record);validate_input_record(run/'authorization.json',{'kernel':KERNEL,'loader':loader_copy})
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single,one-insn-per-tb=on','-cpu',kernel_cpu_argument(),
        '-m','512','-smp','1','-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none',
        '-no-reboot','-no-shutdown','-S','-kernel',str(loader_copy),'-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe',
        '-device',f'loader,file={run/"tables.bin"},addr={TABLES:#x},force-raw=on']
    with KERNEL.open('rb') as source:
        for s in handoff['segment_mapping']['segments']:
            source.seek(s['source_offset']);data=source.read(s['file_bytes'])
            if hashlib.sha256(data).hexdigest()!=s['source_sha256']:raise ValueError('Source segment changed')
            target=run/f"segment-{s['index']}.bin";target.write_bytes(data)
            args+=['-device',f'loader,file={target},addr={s["staging_physical"]:#x},force-raw=on']
    session=QemuSession(str(qemu),run,args);done=threading.Event();connection=None;remote=None
    deadline=time.monotonic()+15;trace_offset=0
    def guard():
        while not done.wait(.01):
            trace=run/'qemu-trace.log';over=trace.exists() and trace.stat().st_size>8<<20
            if time.monotonic()>=deadline or over:
                report['timeout_reached']=not over;report['trace_limit_reached']=over
                if session.proc is not None and session.proc.poll() is None:
                    session.proc.kill();return
    watchdog=threading.Thread(target=guard,daemon=True);watchdog.start()
    def snapshot(label):
        state=dict(label=label,registers=remote.architectural_registers())
        report['snapshots'].append(state);return state['registers']
    def verify_segments(when):
        rows=[]
        for s in handoff['segment_mapping']['segments']:
            target=run/f"{when}-{s['index']}.bin"
            session.qmp('pmemsave',{'val':s['staging_physical'],'size':s['file_bytes'],'filename':str(target)})
            digest=sha256(target);rows.append(dict(index=s['index'],sha256=digest))
            if digest!=s['source_sha256']:raise ValueError('Kernel segment changed')
        report[when+'_segments']=rows
    try:
        with session:
            report['qemu_process_count']=1;connection,_=listener.accept();remote=Remote(connection)
            remote.command('qSupported:xmlRegisters=i386')
            if 'i386:x86-64' not in remote.command('qXfer:features:read:target.xml:0,1000'):raise RemoteError('Unexpected ABI')
            for address in (ENTRY,FRONTIER,handoff['fail_stop_idt']['handler']):
                if remote.command(f'Z1,{address:x},1')!='OK':raise RemoteError('Hardware breakpoint rejected')
            verify_segments('before')
            stopped=remote.command('c');state=snapshot('kernel-entry')
            if not stopped.startswith(('T05','S05')) or state['rip']!=ENTRY:raise RemoteError('Synthetic handoff did not reach original entry')
            report['entry_reached']=True
            if (state['rsp'],state['cr0'],state['cr3'],state['cr4'],state['efer'],state['fs_base'],state['gs_base'],state['k_gs_base'])!=(TOP,0x80010033,TABLES,0x20,0xd00,0,0,0):
                raise ValueError('Observed handoff differs from documented synthetic state')
            report['entry_registers_hmp']=session.qmp('human-monitor-command',{'command-line':'info registers'})
            trace_offset=(run/'qemu-trace.log').stat().st_size
            session.qmp('human-monitor-command',{'command-line':'log int,cpu,exec,nochain,guest_errors'})
            remote.command(f'z1,{ENTRY:x},1')
            report['write_target_before']=remote.memory(0x472,2).hex()
            if report['write_target_before']!='0000':raise ValueError('Synthetic write baseline differs')
            pc=ENTRY
            for index,encoded in enumerate(STEP_BYTES):
                expected=bytes.fromhex(encoded);prior=snapshot('before-step-'+str(index+1))
                if prior['rip']!=pc or remote.memory(pc,len(expected))!=expected:raise ValueError('Original instruction bytes/RIP differ')
                report['last_attempted_instruction']=dict(rip=pc,bytes_hex=encoded)
                stop=remote.command('s');after=snapshot('after-step-'+str(index+1))
                if not stop.startswith(('T05','S05')) or after['rip']!=pc+len(expected):
                    report['stop_reason']='unexpected-stop-or-exception';break
                effect={}
                if index==0:
                    effect['write_target_after']=remote.memory(0x472,2).hex()
                    if effect['write_target_after']!='3412':raise ValueError('First instruction memory effect absent')
                    report['first_instruction_executed']=True
                elif index==1:
                    effect['pushed_qword_hex']=remote.memory(after['rsp'],8).hex()
                    if after['rsp']!=prior['rsp']-8 or effect['pushed_qword_hex']!='0200000000000000':raise ValueError('PUSH effect absent')
                elif index==2:
                    if after['rsp']!=prior['rsp']+8 or after['eflags']&~0x100!=2:raise ValueError('POPF effect absent')
                elif after['rbp']!=prior['rsp'] or after['rbp']==prior['rbp']:raise ValueError('MOV RBP effect absent')
                report['steps'].append(dict(before=prior,after=after,bytes_hex=encoded,effect=effect,verified=True))
                report['verified_instruction_count']+=1;pc=after['rip']
            if report['verified_instruction_count']==4:
                state=snapshot('unknown-dependency-boundary')
                address=state['rbp']+4
                saved=run/'observed-tables.bin'
                session.qmp('pmemsave',{'val':TABLES,'size':len(tables),'filename':str(saved)})
                translation=walk(saved.read_bytes(),address)
                if state['rip']!=FRONTIER or translation['present']:raise ValueError('Unknown dependency guard differs')
                report.update(stop_reason='stopped-before-unknown-loader-argument',
                    unexecuted_instruction=dict(rip=FRONTIER,bytes_hex='8b7d04',assembly='mov edi,[rbp+4]',read_address=address,
                        translation=translation,sony_argument_value=None),
                    final_registers=state)
            report['stop_registers_hmp']=session.qmp('human-monitor-command',{'command-line':'info registers'})
            verify_segments('after')
            report['final_status']=session.qmp('query-status')
            session.qmp('quit');session.proc.wait(timeout=3)
    except (ValueError,OSError,RuntimeError,RemoteError) as exc:
        report['observer_error']=f'{type(exc).__name__}: {exc}'
        if report['stop_reason']=='not-started':report['stop_reason']='observer-or-handoff-stop'
    finally:
        done.set();watchdog.join(timeout=1)
        # The owned QEMU is closed before RSP disconnect; never detach/resume.
        session.close()
        if connection is not None:connection.close()
        listener.close()
        if remote is not None:write_json(run/'gdb-transcript.json',remote.log)
    trace=(run/'qemu-trace.log').read_text(errors='replace') if (run/'qemu-trace.log').exists() else ''
    kernel_trace=trace[trace_offset:]
    report['kernel_exception_vectors']=[int(v,16) for v in re.findall(r'v=([0-9a-f]+) e=',kernel_trace)]
    report['qemu_exit_code']=session.proc.poll() if session.proc is not None else None
    report['original_unchanged']=sha256(KERNEL)==before['sha256'] and KERNEL.stat().st_mtime_ns==before['mtime_ns']
    report['qemu_unchanged']=sha256(qemu)==report['qemu_sha256']
    report['last_verified_instruction']=report['steps'][-1] if report['steps'] else None
    report['synthetic_handoff']=handoff
    report['trace_scope_offset_bytes']=trace_offset
    write_json(run/'report.json',report)
    for name in ('report.json','handoff.json','authorization.json','launch.json','qmp.json','gdb-transcript.json','qemu-trace.log','stderr.log'):
        path=run/name
        if path.exists():(OUT/name).write_bytes(path.read_bytes())
    return report
