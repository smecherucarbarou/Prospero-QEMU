"""Own diagnostic guests; measure default/strict policies without Sony code."""
import json
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import threading
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,QemuSession,new_run,sha256,tool,write_json
from ps5lab.globe_entry_probe import make_tables,TABLES
from ps5lab.globe_preload import map_ranges
from ps5lab.gdb_remote import Remote
from ps5lab.debugextn import CASES,HANDLER_CASES,LEGACY_LBR_CASES,decode_mailbox,validate_mailbox,cpuid_contract

OUT=ROOT/'evidence/globe700-msr';OUT.mkdir(parents=True,exist_ok=True)


def probe(model,strict,*,handler_diagnostics=False,output=OUT,qemu=None,cpu_extra='',legacy_disabled=False):
    cases=LEGACY_LBR_CASES if legacy_disabled else (HANDLER_CASES if handler_diagnostics else CASES)
    build=ROOT/('build/globe-handler-msrs' if handler_diagnostics else 'build/globe-debugextn');build.mkdir(parents=True,exist_ok=True)
    loader=build/'loader.bin';source=ROOT/'guest/sony/globe-entry-probe.asm'
    subprocess.run([tool('nasm',[]),'-Werror','-f','bin',
        '-DLAB_DEBUGEXT_CAPTURE=1',*(['-DLAB_HANDLER_DIAGNOSTICS=1'] if handler_diagnostics else []),
        *(['-DLAB_LEGACY_LBR_DISABLED=1'] if legacy_disabled else []),
        '-I',str(source.parent)+'/',str(source),'-o',str(loader)],check=True,timeout=15)
    raw=loader.read_bytes();stop,gp,buffer,read,write=struct.unpack_from('<5Q',raw,64)
    tables,mapping=make_tables(dict(segments=[]),len(raw))
    tables,mapping=map_ranges(tables,mapping,[dict(va=buffer,pa=buffer,size=4096,role='Own diagnostic mailbox')])
    label=model+('-strict' if strict else '-legacy');run=new_run('debugextn-'+label)
    (run/'loader.bin').write_bytes(raw);(run/'tables.bin').write_bytes(tables)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    cpu=model+f',x-ps5lab-strict-msr={"on" if strict else "off"}'+cpu_extra
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',cpu,'-m','512','-smp','1',
        '-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none',
        '-no-reboot','-no-shutdown','-S','-kernel',str(run/'loader.bin'),
        '-device',f'loader,file={run/"tables.bin"},addr={TABLES:#x},force-raw=on',
        '-d','int,guest_errors,unimp','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    qemu=Path(qemu) if qemu else ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    session=QemuSession(str(qemu),run,args)
    done=threading.Event();deadline=time.monotonic()+15;remote=None;conn=None;report=dict(passed=False,run_dir=str(run))
    def watchdog():
        while not done.wait(.01):
            if time.monotonic()>=deadline and session.proc and session.proc.poll() is None:session.proc.kill();return
    guard=threading.Thread(target=watchdog,daemon=True);guard.start()
    try:
        with session:
            conn,_=listener.accept();conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1);remote=Remote(conn)
            remote.command('qSupported:xmlRegisters=i386');assert remote.command(f'Z1,{stop:x},1')=='OK'
            status=remote.command('c');state=remote.architectural_registers()
            assert status.startswith(('T05','S05')) and state['rip']==stop
            mailbox=run/'mailbox.bin';session.qmp('pmemsave',{'val':buffer,'size':16+len(cases)*64,'filename':str(mailbox)})
            rows=decode_mailbox(mailbox.read_bytes(),cases);validate_mailbox(rows,strict,read,write,cases)
            report.update(model=model,strict=strict,cpu_argument=cpu,rows=rows,
                own_read_rip=read,own_write_rip=write,own_gp_handler=gp,stop_registers=state,
                qemu_sha256=sha256(qemu),loader_sha256=sha256(run/'loader.bin'),mailbox_sha256=sha256(mailbox),
                sony_bytes_loaded=False,sony_instructions_executed=0)
            session.qmp('quit');session.proc.wait(timeout=3)
        trace=(run/'qemu-trace.log').read_text(errors='replace')
        frames=[(int(e,16),int(rip,16)) for e,rip in re.findall(r'v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)',trace)]
        expected=[(0,r['fault_rip']) for r in rows if r['gp_count']]
        assert frames==expected
        report.update(passed=True,gp_frames_match=True,qemu_exit_code=session.proc.poll())
    except Exception as exc:report['error']=f'{type(exc).__name__}: {exc}'
    finally:
        done.set();guard.join(timeout=1);session.close()
        if conn:conn.close()
        listener.close()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
    write_json(run/'report.json',report);target=output/label;target.mkdir(parents=True,exist_ok=True)
    for filename in ('report.json','launch.json','qmp.json','gdb-transcript.json','qemu-trace.log','mailbox.bin','stderr.log'):
        p=run/filename
        if p.exists():(target/filename).write_bytes(p.read_bytes())
    return report


if __name__=='__main__':
    with (OUT/'own-msr-attempts-claimed.json').open('x') as f:json.dump(dict(scope='Own diagnostic guests only',cases=4),f)
    rows=[]
    for model,strict in (('EPYC',True),('EPYC-Rome',True),('qemu64',True),('EPYC',False)):
        r=probe(model,strict);rows.append(r)
        print(json.dumps({k:r.get(k) for k in ('model','strict','passed','error','run_dir')}),flush=True)
        if not r['passed']:break
    profile=json.loads((ROOT/'evidence/globe700-preload/cpuid-hypervisor-profile.json').read_text())
    result=dict(passed=len(rows)==4 and all(r['passed'] for r in rows),cases=rows,cpuid=cpuid_contract(profile),qemu_cpu_behavior_modified=False)
    write_json(OUT/'own-msr-suite.json',result)
    sys.exit(0 if result['passed'] else 1)
