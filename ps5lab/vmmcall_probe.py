"""Independent authored x86-64 VMMCALL exception and nested-intercept tests."""
import json
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import threading

from .boot import validate_profile
from .gdb_remote import Remote
from .harness import ROOT,QemuSession,new_run,sha256,tool,write_json
from .sony_msr_probe import EXPERIMENT_CPU
from .vmmcall_observer import cpu_observation

LABELS='call_site ud_handler gp_handler enable_site vmrun_site host_exit'.split()


def build(*,svme=False,nested=False,selector=0x14):
    output=ROOT/f'build/vmmcall-probe/{int(svme)}-{int(nested)}-{selector:x}'
    output.mkdir(parents=True,exist_ok=True)
    m=validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    constants={k.upper():int(v) for k,v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base']>>39)&511,DMAP_PDPT=(m['dmap_base']>>30)&511,
                     KERNEL_BYTES=0,SET_SVME=int(svme),NESTED=int(nested),SELECTOR=selector)
    commands=[]
    for source,role in [('guest/boot/vmmcall-probe.asm','kernel'),('guest/boot/loader.asm','loader')]:
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin','-I',str(output)+'/',
              str(ROOT/source),'-o',str(output/(role+'.bin'))]
        result=subprocess.run(argv,capture_output=True,timeout=15)
        if result.returncode:raise ValueError(result.stderr.decode())
        commands.append(argv)
        if role=='kernel':constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();at=m['kernel_entry']-m['kernel_va']
    assert raw[at+8:at+16]==b'VMMCALL1'
    labels=dict(zip(LABELS,struct.unpack_from('<6Q',raw,at+16)))
    write_json(output/'build.json',dict(commands=commands,labels=labels,configuration=dict(svme=svme,nested=nested,selector=selector),
        source_sha256={p:sha256(ROOT/p) for p in ('guest/boot/vmmcall-probe.asm','guest/boot/loader.asm')}))
    return output,labels


def run_case(qemu,name,*,svm=True,svme=False,nested=False,selector=0x14):
    build_dir,labels=build(svme=svme,nested=nested,selector=selector)
    run=new_run('vmmcall-'+name)
    for filename in ('kernel.bin','loader.bin','layout.inc','build.json'):shutil.copy2(build_dir/filename,run/filename)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    cpu=EXPERIMENT_CPU+(',svm=off' if not svm else '')
    argv=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',cpu,'-m','768','-smp','1',
          '-nodefaults','-nic','none','-display','none','-monitor','none','-serial','none','-S','-no-reboot','-no-shutdown',
          '-kernel',str(run/'loader.bin'),'-initrd',str(run/'kernel.bin'),'-d','int,guest_errors','-D','qemu-trace.log',
          '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    report=dict(schema='vmmcall-probe-v1',name=name,run_dir=str(run),passed=False,sony_bytes_loaded=False,
                cpu=cpu,qemu_sha256=sha256(qemu),configuration=dict(svm=svm,svme=svme,nested=nested,selector=selector),labels=labels)
    conn=None;remote=None;guard=None
    try:
        with QemuSession(str(Path(qemu).resolve()),run,argv) as session:
            guard=threading.Timer(30,session.proc.kill);guard.daemon=True;guard.start()
            conn,_=listener.accept();conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            remote=Remote(conn);remote.command('qSupported:xmlRegisters=i386')
            def add(at):
                if remote.command(f'Z1,{at:x},1')!='OK':raise ValueError('Breakpoint refused')
            def advance():
                packet=remote.command('c');regs=remote.architectural_registers()
                if not packet.startswith(('T05','S05')):raise ValueError('Unexpected RSP stop')
                return regs
            for label in ('call_site','ud_handler','gp_handler','enable_site'):add(labels[label])
            regs=advance()
            if regs['rip']==labels['enable_site']:
                report['enable_before']=regs
                remote.command(f'z1,{labels["enable_site"]:x},1')
                regs=advance()
            report['mailbox_hex']=remote.memory(0x60000,24).hex()
            if regs['rip']==labels['gp_handler']:
                report['setup_fault']=dict(after=regs,frame_hex=remote.memory(regs['rsp'],48).hex(),vector=13)
            else:
                if regs['rip']!=labels['call_site']:raise ValueError('Probe did not reach VMMCALL')
                obs=cpu_observation(remote,session,regs,origin='independent-authored-guest',
                    virtualization=dict(cpuid_svm=bool(struct.unpack_from('<I',bytes.fromhex(report['mailbox_hex']))[0]&4),
                        nested_guest=nested,vmmcall_intercept=nested,accelerator='tcg'))
                report['observation']=obs
                remote.command(f'z1,{labels["call_site"]:x},1')
                if nested:add(labels['host_exit'])
                after=advance();report['after']=after
                obs['instruction_attempted']=True
                if nested:
                    report['vmcb_hex']=remote.memory(0x68000,0x600).hex()
                    report['outcome']='vmexit'
                else:
                    report['frame_hex']=remote.memory(after['rsp'],40).hex();report['outcome']='ud'
            session.qmp('quit');session.proc.wait(timeout=3)
    except Exception as exc:report['error']=f'{type(exc).__name__}: {exc}'
    finally:
        if guard:guard.cancel()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
        if conn:conn.close()
        listener.close()
    write_json(run/'report.json',report)
    if not report.get('error'):
        from .vmmcall_verify import verify_probe
        report['verification']=verify_probe(run);report['passed']=True
        write_json(run/'report.json',report)
    return report
