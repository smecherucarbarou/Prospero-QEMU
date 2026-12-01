"""One bounded prefix experiment with explicit lab PFNs and a low-data guard.

Reuses the existing unpatched QEMU, RSP observer, page tables and source loader.
No original Sony argument values are claimed; never consumes low metadata,
dereferences modulep, runs relocations, or substitutes an initialization helper.
"""
import hashlib
import json
import re
import socket
import struct
import subprocess
import threading
import time

from .elf_contract import inspect_elf64, file_offset
from .gdb_remote import Remote, RemoteError
from .globe_entry_probe import (KERNEL, EXPECTED, ENTRY, TABLES, make_tables,
                               walk, prepare as prepare_legacy)
from .globe_layout import prefix_plan
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json
from .kernel_launch import kernel_cpu_argument, validate_input_record

OUT=ROOT/'evidence/globe700-prefix'
ANALYSIS=ROOT/'evidence/globe700-layout'
INIT=0xffffffff80bc9030
STOP=0xffffffff80bc908e
INTERNAL_STACK=0xffffffff83631030
ENTRY_BYTES=('66c70425720400003412','6a02','9d','4889e5','8b7d04','8b7508',
             '488d25930d1e03','31ed','e88c8d7700')
INIT_BYTES=('55','4889e5','4157','4156','4155','4154','53','4883ec28','4989f7',
            '48c705c1418a0300000000','c705bf418a0300000000',
            '48c705bc418a0300000000','c705ba418a0301000000',
            '4989fe','488d3d68bd2703','488d35d1b62703','49c1e70c','49c1e60c','4c893da2418a03')


def admitted_rows():
    rows=[]
    for start,encodings in ((ENTRY,ENTRY_BYTES),(INIT,INIT_BYTES)):
        pc=start
        for encoded in encodings:
            rows.append(dict(rip=pc,bytes_hex=encoded));pc+=len(bytes.fromhex(encoded))
    if pc!=STOP:raise ValueError('Invalid static frontier')
    return rows


def expectation(index, before, plan):
    """Independent architectural effects for the finite 28-instruction prefix."""
    rows=admitted_rows();row=rows[index]
    if before['rip']!=row['rip']:raise ValueError('Noncontiguous instruction history')
    updates=dict(rip=rows[index+1]['rip'] if index+1<len(rows) else STOP)
    memory=None;flags_changed=index in (7,16,25,26)
    def store(at,value,size):return dict(address=at,bytes_hex=value.to_bytes(size,'little').hex())
    def push(value):
        updates['rsp']=before['rsp']-8
        return store(updates['rsp'],value,8)
    if index==0:memory=store(0x472,0x1234,2)
    elif index==1:memory=push(2)
    elif index==2:updates.update(rsp=before['rsp']+8,eflags=2)
    elif index==3:updates['rbp']=before['rsp']
    elif index==4:updates['rdi']=plan['module_pfn']
    elif index==5:updates['rsi']=plan['end_pfn']
    elif index==6:updates['rsp']=INTERNAL_STACK
    elif index==7:updates['rbp']=0
    elif index==8:memory=push(ENTRY+0x24)
    elif index==9:memory=push(before['rbp'])
    elif index==10:updates['rbp']=before['rsp']
    elif 11<=index<=15:memory=push(before[('r15','r14','r13','r12','rbx')[index-11]])
    elif index==16:updates['rsp']=before['rsp']-0x28
    elif index==17:updates['r15']=before['rsi']
    elif index in (18,19,20,21):
        at,size,value=((0xffffffff8446d210,8,0),(0xffffffff8446d218,4,0),
                       (0xffffffff8446d220,8,0),(0xffffffff8446d228,4,1))[index-18]
        memory=store(at,value,size)
    elif index==22:updates['r14']=before['rdi']
    elif index==23:updates['rdi']=0xffffffff83e44de0
    elif index==24:updates['rsi']=0xffffffff83e44750
    elif index==25:updates['r15']=before['r15']<<12
    elif index==26:updates['r14']=before['r14']<<12
    elif index==27:memory=store(0xffffffff8446d230,before['r15'],8)
    else:raise ValueError('Unadmitted step')
    return updates,memory,flags_changed


def validate_steps(steps, plan):
    if len(steps)!=28:raise ValueError('Exactly 28 observed original steps required')
    for i,step in enumerate(steps):
        row=admitted_rows()[i]
        if step['bytes_hex']!=row['bytes_hex']:raise ValueError('Original opcode differs')
        if i and steps[i-1]['after']!=step['before']:raise ValueError('Disconnected state history')
        updates,memory,flags_changed=expectation(i,step['before'],plan)
        expected=dict(step['before'],**updates)
        for name,value in expected.items():
            if name=='eflags' and flags_changed:continue
            if step['after'].get(name)!=value:raise ValueError(f'Step {i+1} register {name} differs')
        if flags_changed:
            value,mask=defined_flags(i,step['before'],updates)
            if step['after']['eflags']&mask!=value&mask:raise ValueError('Defined arithmetic flags differ')
        if memory is not None and step.get('memory_after')!=memory:
            raise ValueError('Observed memory effect differs')
    if steps[-1]['after']['rip']!=STOP:raise ValueError('Unknown-input frontier crossed')
    return True


def defined_flags(index, before, updates):
    """Check defined arithmetic flags; preserve all non-arithmetic flag bits."""
    arithmetic=0x8d5  # OF,SF,ZF,AF,PF,CF
    if index==7:
        return (before['eflags']&~arithmetic)|0x44, ~0x10  # XOR leaves AF undefined.
    if index==16:
        a=before['rsp'];b=0x28;value=updates['rsp'];mask=-1
        cf=int(a<b);af=((a^b^value)>>4)&1
        of=int(bool((a^b)&(a^value)&(1<<63)))
    elif index in (25,26):
        name='r15' if index==25 else 'r14';a=before[name];value=updates[name]
        cf=(a>>(64-12))&1;af=of=0;mask=~0x810  # AF and multi-bit SHL OF undefined.
    else:raise ValueError('No flag-changing admitted instruction')
    zf=int(value==0);sf=(value>>63)&1;pf=int((value&255).bit_count()%2==0)
    flags=cf|(pf<<2)|(af<<4)|(zf<<6)|(sf<<7)|(of<<11)
    return (before['eflags']&~arithmetic)|flags,mask


def prepare():
    static=json.loads((ANALYSIS/'prefix-plan.json').read_text())
    audit=json.loads((ANALYSIS/'analysis.json').read_text())
    if not audit['independent_parsers_agree_on_every_rela'] or static['kernel_sha256']!=EXPECTED:
        raise ValueError('Independent static analysis missing')
    c=inspect_elf64(KERNEL)
    rows=admitted_rows()
    if [{k:r[k] for k in ('rip','bytes_hex')} for r in static['entry']+static['init']]!=rows:
        raise ValueError('Independent decoders disagree on admitted prefix')
    p=prefix_plan(c,rows[:9],rows[9:])
    if p!=static['plan']:raise ValueError('Static plan changed')
    before,default,_,_,old=prepare_legacy()
    # Opt-in macros must preserve the original four-step loader byte-for-byte.
    historic=json.loads((ROOT/'evidence/prototype-700-entry/report.json').read_text())
    if sha256(default)!=historic['synthetic_handoff']['loader_sha256']:
        raise ValueError('Default legacy loader changed')
    build=ROOT/'build/globe-prefix';build.mkdir(parents=True,exist_ok=True)
    loader=build/'loader.bin';source=ROOT/'guest/sony/globe-entry-probe.asm'
    nasm=tool('nasm',[])
    result=subprocess.run([nasm,'-Werror','-f','bin',f'-DSTACK_TOP={p["stack_top"]}',
        '-DLAB_ARGUMENT_PFNS=1',f'-DLAB_MODULE_PFN={p["module_pfn"]}',f'-DLAB_END_PFN={p["end_pfn"]}',
        str(source),'-o',str(loader),'-l',str(build/'loader.lst')],capture_output=True,timeout=15)
    (build/'build.log').write_bytes(result.stdout+result.stderr)
    if result.returncode:raise ValueError(result.stderr.decode(errors='replace'))
    raw=loader.read_bytes();_,trap,idt,end=struct.unpack_from('<4Q',raw,32)
    if end!=0x100000+len(raw):raise ValueError('Loader metadata differs')
    tables,mapping=make_tables(old['segment_mapping'],len(raw))
    if walk(tables,0x9bf4c)['present'] or not walk(tables,p['stack_top']+8)['present']:
        raise ValueError('Guard/stack differs')
    handoff=dict(schema='globe700-lab-prefix-handoff-v1',plan=p,
        segment_mapping=old['segment_mapping'],legacy_default_loader_unchanged=True,
        loader_sha256=sha256(loader),loader_source_sha256=sha256(source),
        fail_stop_idt=dict(handler=trap,base=idt),page_tables_sha256=hashlib.sha256(tables).hexdigest(),
        contract='Experimental laboratory page reservations in PFN units; never original Sony values. Module page reserved only, has no fabricated preload records and is not dereferenced.',
        unknown_low_memory_page_present=False,relocations_applied=False,kdata_loaded=False,
        full_sony_boot=False,kernel_header_modified=False,kernel_code_modified=False)
    return before,loader,tables,mapping,handoff


def run_once():
    before,loader,tables,mapping,handoff=prepare();OUT.mkdir(parents=True,exist_ok=True)
    with (OUT/'attempt-claimed.json').open('x',encoding='utf-8') as f:
        json.dump(dict(kernel_sha256=EXPECTED,scope='One new experiment: 28-step prefix, stop before 0x9bf4c read; lab PFNs, no Sony values invented'),f)
    run=new_run('globe700-init-prefix');qemu=ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    report=dict(schema='globe700-init-prefix-observation-v1',run_dir=str(run),kernel_sha256=EXPECTED,
        qemu_sha256=sha256(qemu),steps=[],timeout_seconds=15,timeout_reached=False,trace_limit_reached=False,
        qemu_process_count=0,initialization_function_entered=False,initialization_function_completed=False,
        meaningful_full_kernel_initialization=False,full_sony_boot=False,stop_reason='not-started')
    write_json(run/'handoff.json',handoff);(run/'tables.bin').write_bytes(tables)
    loader_copy=run/'loader.bin';loader_copy.write_bytes(loader.read_bytes())
    record=dict(execution_authorized=True,permitted_use='User requests continued controlled execution when technically justified; one bounded admitted prefix, experimental assumptions explicit, unknown low metadata guarded',
        artifacts=dict(kernel=dict(sha256=EXPECTED,provenance='Exact user-supplied local Globe 7.00 ELF'),
            loader=dict(sha256=sha256(loader_copy),provenance='Existing source-built loader with explicit laboratory PFNs; no kernel patches')))
    write_json(run/'authorization.json',record);validate_input_record(run/'authorization.json',{'kernel':KERNEL,'loader':loader_copy})
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single,one-insn-per-tb=on','-cpu',kernel_cpu_argument(),
        '-m','512','-smp','1','-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none',
        '-no-reboot','-no-shutdown','-S','-kernel',str(loader_copy),'-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe',
        '-device',f'loader,file={run/"tables.bin"},addr={TABLES:#x},force-raw=on']
    with KERNEL.open('rb') as stream:
        for s in handoff['segment_mapping']['segments']:
            stream.seek(s['source_offset']);data=stream.read(s['file_bytes'])
            if hashlib.sha256(data).hexdigest()!=s['source_sha256']:raise ValueError('Source changed')
            path=run/f"segment-{s['index']}.bin";path.write_bytes(data)
            args+=['-device',f'loader,file={path},addr={s["staging_physical"]:#x},force-raw=on']
    session=QemuSession(str(qemu),run,args);done=threading.Event();remote=None;conn=None
    deadline=time.monotonic()+15;trace_offset=0
    def guard():
        while not done.wait(.01):
            path=run/'qemu-trace.log';over=path.exists() and path.stat().st_size>8<<20
            if over or time.monotonic()>=deadline:
                report['timeout_reached']=not over;report['trace_limit_reached']=over
                if session.proc is not None and session.proc.poll() is None:session.proc.kill();return
    watchdog=threading.Thread(target=guard,daemon=True);watchdog.start()
    try:
        with session:
            report['qemu_process_count']=1;conn,_=listener.accept();remote=Remote(conn)
            remote.command('qSupported:xmlRegisters=i386')
            if 'i386:x86-64' not in remote.command('qXfer:features:read:target.xml:0,1000'):raise RemoteError('ABI differs')
            for address in (ENTRY,STOP,handoff['fail_stop_idt']['handler']):
                if remote.command(f'Z1,{address:x},1')!='OK':raise RemoteError('Breakpoint rejected')
            def verify_segments(when):
                records=[]
                for s in handoff['segment_mapping']['segments']:
                    target=run/f"{when}-{s['index']}.bin"
                    session.qmp('pmemsave',{'val':s['staging_physical'],'size':s['file_bytes'],'filename':str(target)})
                    digest=sha256(target)
                    if digest!=s['source_sha256']:raise ValueError('File-backed kernel bytes changed')
                    records.append(dict(index=s['index'],sha256=digest))
                report[when+'_segments']=records
            verify_segments('before');stop=remote.command('c');state=remote.architectural_registers()
            if not stop.startswith(('T05','S05')) or state['rip']!=ENTRY:raise ValueError('Entry not reached')
            report['entry_registers']=state
            if state['rsp']!=handoff['plan']['stack_top']:raise ValueError('Lab stack differs')
            args_hex=remote.memory(state['rsp'],12).hex();report['entry_argument_bytes_hex']=args_hex
            if args_hex!=struct.pack('<III',0,handoff['plan']['module_pfn'],handoff['plan']['end_pfn']).hex():
                raise ValueError('Argument bytes differ')
            trace_offset=(run/'qemu-trace.log').stat().st_size
            session.qmp('human-monitor-command',{'command-line':'log int,cpu,exec,nochain,guest_errors'})
            remote.command(f'z1,{ENTRY:x},1')
            for index,row in enumerate(admitted_rows()):
                prior=remote.architectural_registers();raw=bytes.fromhex(row['bytes_hex'])
                if prior['rip']!=row['rip'] or remote.memory(row['rip'],len(raw))!=raw:raise ValueError('Original bytes/RIP differ')
                _,effect,_=expectation(index,prior,handoff['plan'])
                item=dict(bytes_hex=row['bytes_hex'],before=prior)
                if effect:item['memory_before']=dict(address=effect['address'],bytes_hex=remote.memory(effect['address'],len(bytes.fromhex(effect['bytes_hex']))).hex())
                stopped=remote.command('s');after=remote.architectural_registers();item['after']=after
                if not stopped.startswith(('T05','S05')):raise ValueError('Unexpected stop')
                if effect:item['memory_after']=dict(address=effect['address'],bytes_hex=remote.memory(effect['address'],len(bytes.fromhex(effect['bytes_hex']))).hex())
                report['steps'].append(item)
                # Validate the accumulated trace at each frontier using the same finite oracle.
                updates,_,changed=expectation(index,prior,handoff['plan'])
                for name,value in dict(prior,**updates).items():
                    if name=='eflags' and changed:continue
                    if after[name]!=value:raise ValueError(f'Step {index+1} register {name} differs')
                if effect and item['memory_after']!=effect:raise ValueError('Memory effect absent')
            validate_steps(report['steps'],handoff['plan'])
            observed=run/'observed-tables.bin'
            session.qmp('pmemsave',{'val':TABLES,'size':len(tables),'filename':str(observed)})
            blob=observed.read_bytes()
            if walk(blob,0x9bf4c)['present']:raise ValueError('Unknown metadata mapped')
            for va,m in mapping.items():
                if walk(blob,va).get('physical')!=m['pa']:raise ValueError('Observed mapping changed')
            report.update(verified_instruction_count=28,initialization_function_entered=True,
                initialization_function_entry=INIT,observed_mapped_pages=len(mapping),
                stop_reason='stopped-before-unknown-low-memory-metadata',final_registers=report['steps'][-1]['after'],
                low_metadata_translation=walk(blob,0x9bf4c),admitted_prefix_validated=True)
            report['stop_registers_hmp']=session.qmp('human-monitor-command',{'command-line':'info registers'})
            verify_segments('after');session.qmp('quit');session.proc.wait(timeout=3)
    except (ValueError,OSError,RuntimeError,RemoteError) as exc:
        report['observer_error']=f'{type(exc).__name__}: {exc}'
    finally:
        done.set();watchdog.join(timeout=1);session.close()
        if conn:conn.close()
        listener.close()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
    trace=(run/'qemu-trace.log').read_text(errors='replace') if (run/'qemu-trace.log').exists() else ''
    report['kernel_exception_vectors']=[int(x,16) for x in re.findall(r'v=([0-9a-f]+) e=',trace[trace_offset:])]
    report['trace_scope_offset_bytes']=trace_offset
    report['qemu_exit_code']=session.proc.poll() if session.proc else None
    report['original_unchanged']=sha256(KERNEL)==before['sha256'] and KERNEL.stat().st_mtime_ns==before['mtime_ns']
    report['qemu_unchanged']=sha256(qemu)==report['qemu_sha256']
    report['handoff']=handoff;write_json(run/'report.json',report)
    for name in ('report.json','handoff.json','authorization.json','launch.json','qmp.json','gdb-transcript.json','qemu-trace.log','stderr.log'):
        path=run/name
        if path.exists():(OUT/name).write_bytes(path.read_bytes())
    if (run/'observed-tables.bin').exists():(OUT/'observed-tables.bin').write_bytes((run/'observed-tables.bin').read_bytes())
    return report
