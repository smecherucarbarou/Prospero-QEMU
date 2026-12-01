"""Measure the existing QEMU CPU with an own guest, never a Sony payload."""
import json
import argparse
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import make_tables,TABLES
from ps5lab.globe_preload import map_ranges
from ps5lab.harness import ROOT,QemuSession,new_run,sha256,tool,write_json
from ps5lab.gdb_remote import Remote
from ps5lab.kernel_launch import kernel_cpu_argument

OUT=ROOT/'evidence/globe700-preload'


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--with-hypervisor',action='store_true')
    parser.add_argument('--cpuid-masquerade-active',action='store_true',help='Verify the separate experimental identity provider using this existing native CPUID guest')
    parser.add_argument('--cpuid-native-model-id-after-enable',help='Own-guest negative control: change the underlying CPU brand after freezing identity')
    parser.add_argument('--output',type=Path,default=OUT)
    parser.add_argument('--qemu',type=Path,default=ROOT/'build/qemu-display/qemu-system-x86_64.exe')
    parser.add_argument('--cpu',default=kernel_cpu_argument());options=parser.parse_args()
    output=options.output;output.mkdir(parents=True,exist_ok=True)
    count=1184 if options.with_hypervisor else 1152
    prefix='cpuid-hypervisor' if options.with_hypervisor else 'cpuid'
    build=ROOT/'build/globe-cpuid';build.mkdir(parents=True,exist_ok=True);loader=build/'loader.bin'
    nasm=tool('nasm',[])
    subprocess.run([nasm,'-Werror','-f','bin','-DLAB_CPUID_CAPTURE=1',*(['-DLAB_CPUID_HYPERVISOR=1'] if options.with_hypervisor else []),str(ROOT/'guest/sony/globe-entry-probe.asm'),'-o',str(loader)],check=True,timeout=15)
    raw=loader.read_bytes();stop,buffer=struct.unpack_from('<QQ',raw,64)
    tables,mapping=make_tables(dict(segments=[]),len(raw))
    tables,mapping=map_ranges(tables,mapping,[dict(va=buffer,pa=buffer,size=32768,role='Own CPUID measurement buffer')])
    with (output/(prefix+'-probe-claimed.json')).open('x') as f:json.dump(dict(scope='Own CPUID guest; zero Sony bytes loaded',record_count=count),f)
    run=new_run('globe700-cpuid-profile');(run/'loader.bin').write_bytes(raw);(run/'tables.bin').write_bytes(tables)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    qemu=options.qemu.resolve()
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',options.cpu,'-m','512','-smp','1',
        '-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none','-no-reboot','-no-shutdown','-S',
        '-kernel',str(run/'loader.bin'),'-device',f'loader,file={run/"tables.bin"},addr={TABLES:#x},force-raw=on',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    session=QemuSession(str(qemu),run,args);done=threading.Event();conn=None;remote=None;deadline=time.monotonic()+15
    def watchdog():
        while not done.wait(.01):
            if time.monotonic()>deadline and session.proc and session.proc.poll() is None:session.proc.kill();return
    guard=threading.Thread(target=watchdog,daemon=True);guard.start()
    try:
        with session:
            conn,_=listener.accept();remote=Remote(conn);remote.command('qSupported:xmlRegisters=i386')
            assert 'i386:x86-64' in remote.command('qXfer:features:read:target.xml:0,1000')
            personality=None
            if options.cpuid_masquerade_active:
                cpus=session.qmp('query-cpus-fast');assert len(cpus)==1
                cpu_path=cpus[0]['qom-path']
                assert session.qmp('qom-get',dict(path=cpu_path,property='x-ps5lab-cpuid-masquerade')) is True
                session.qmp('qom-set',dict(path=cpu_path,property='x-ps5lab-cpuid-masquerade-active',value=True))
                assert session.qmp('qom-get',dict(path=cpu_path,property='x-ps5lab-cpuid-masquerade-active')) is True
                personality=session.qmp('qom-get',dict(path=cpu_path,property='x-ps5lab-cpuid-personality'))
                if options.cpuid_native_model_id_after_enable:
                    session.qmp('qom-set',dict(path=cpu_path,property='model-id',value=options.cpuid_native_model_id_after_enable))
                    assert session.qmp('qom-get',dict(path=cpu_path,property='model-id'))==options.cpuid_native_model_id_after_enable
            elif options.cpuid_native_model_id_after_enable:raise ValueError('Identity negative control requires provider activation')
            assert remote.command(f'Z1,{stop:x},1')=='OK';status=remote.command('c');state=remote.architectural_registers()
            assert status.startswith(('T05','S05')) and state['rip']==stop
            target=run/'cpuid.bin';session.qmp('pmemsave',{'val':buffer,'size':16+count*24,'filename':str(target)})
            result=target.read_bytes();assert struct.unpack_from('<II',result)==(0x43505549,count)
            rows=[]
            for off in range(16,len(result),24):
                leaf,subleaf,a,b,c,d=struct.unpack_from('<6I',result,off)
                rows.append(dict(leaf=leaf,subleaf=subleaf,eax=a,ebx=b,ecx=c,edx=d))
            leaves=[*range(33),*range(0x80000000,0x80000027),*([0x40000000,0x40000001] if options.with_hypervisor else [])]
            assert {(r['leaf'],r['subleaf']) for r in rows}=={(l,s) for l in leaves for s in range(16)}
            if options.with_hypervisor:
                previous=json.loads((output/'cpuid-profile.json').read_text())
                lookup={(r['leaf'],r['subleaf']):r for r in rows}
                assert all(lookup[(r['leaf'],r['subleaf'])]==r for r in previous['rows'])
            report=dict(schema='globe700-measured-cpuid-v1',qemu_sha256=sha256(qemu),cpu_argument=options.cpu,
                cpu_count=1,measured_state=dict(cr0=state['cr0'],cr4=state['cr4'],efer=state['efer']),
                rows=rows,buffer_sha256=sha256(target),loader_sha256=sha256(loader),run_dir=str(run),
                sony_bytes_loaded=False,sony_instructions_executed=0)
            if personality:
                served=session.qmp('qom-get',dict(path=cpu_path,property='x-ps5lab-cpuid-queries'))
                assert served>=count
                report['active_personality']=dict(policy=json.loads(personality),native_cpuid_queries=served)
                report['active_personality']['underlying_model_id_changed_to']=options.cpuid_native_model_id_after_enable
            session.qmp('quit');session.proc.wait(timeout=3)
    finally:
        done.set();guard.join(timeout=1);session.close()
        if conn:conn.close()
        listener.close()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
    report['qemu_exit_code']=session.proc.poll();write_json(output/(prefix+'-profile.json'),report)
    for name in ('launch.json','qmp.json','gdb-transcript.json','stderr.log','cpuid.bin'):
        path=run/name
        if path.exists():(output/(prefix+'-'+name)).write_bytes(path.read_bytes())
    print(json.dumps(dict(measured_leaves=count,sony_instructions_executed=0,context=report['measured_state']),indent=2))


if __name__=='__main__':main()
