"""One bounded BIOS/own-loader probe; no Sony bytes loaded or executed."""
import json
import argparse
from pathlib import Path
import socket
import struct
import sys
import threading
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_prefix_probe import prepare
from ps5lab.gdb_remote import Remote
from ps5lab.harness import ROOT,QemuSession,new_run,sha256,write_json
from ps5lab.kernel_launch import kernel_cpu_argument
from ps5lab.efi_guest_map import parse_e820

OUT=ROOT/'evidence/globe700-preload'


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--ram-mib',type=int,default=512);parser.add_argument('--output',type=Path,default=OUT)
    parser.add_argument('--qemu',type=Path,default=ROOT/'build/qemu-display/qemu-system-x86_64.exe')
    parser.add_argument('--cpu',default=kernel_cpu_argument());options=parser.parse_args()
    output=options.output;output.mkdir(parents=True,exist_ok=True)
    _,loader,_,_,_=prepare();raw=loader.read_bytes();start=struct.unpack_from('<I',raw,28)[0]
    OUT.mkdir(parents=True,exist_ok=True)
    with (output/'ram-probe-claimed.json').open('x') as f:json.dump(dict(scope='BIOS memory discovery only; original kernel never staged'),f)
    run=new_run('globe700-ram-layout');owned=run/'loader.bin';owned.write_bytes(raw)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    qemu=options.qemu.resolve()
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',options.cpu,'-m',str(options.ram_mib),'-smp','1',
        '-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none','-no-reboot','-no-shutdown','-S',
        '-kernel',str(owned),'-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    session=QemuSession(str(qemu),run,args);done=threading.Event();conn=None;remote=None;deadline=time.monotonic()+15
    def watchdog():
        while not done.wait(.01):
            if time.monotonic()>deadline and session.proc and session.proc.poll() is None:session.proc.kill();return
    guard=threading.Thread(target=watchdog,daemon=True);guard.start()
    try:
        with session:
            conn,_=listener.accept();remote=Remote(conn);remote.command('qSupported:xmlRegisters=i386')
            assert 'i386:x86-64' in remote.command('qXfer:features:read:target.xml:0,1000')
            assert remote.command(f'Z1,{start:x},1')=='OK'
            status=remote.command('c');state=remote.architectural_registers()
            assert status.startswith(('T05','S05')) and state['rip']==start and state['rax']==0x2badb002
            mbi=state['rbx'];assert mbi<0x100000
            info=remote.memory(mbi,88);flags=struct.unpack_from('<I',info)[0]
            length,address=struct.unpack_from('<II',info,44)
            assert flags&64 and 0<length<=16384 and address+length<=0x100000
            e820raw=remote.memory(address,length);rows=parse_e820(e820raw)
            summary=session.qmp('query-memory-size-summary');assert summary['base-memory']==options.ram_mib<<20
            mtree=session.qmp('human-monitor-command',{'command-line':'info mtree -f'})
            roms=session.qmp('human-monitor-command',{'command-line':'info roms'})
            (run/'e820.bin').write_bytes(e820raw);(run/'multiboot-info.bin').write_bytes(info)
            (run/'memory-tree.txt').write_text(mtree,encoding='utf-8');(run/'roms.txt').write_text(roms,encoding='utf-8')
            report=dict(schema='globe700-observed-ram-v1',run_dir=str(run),qemu_sha256=sha256(qemu),
                experimental_large_ram=options.ram_mib!=512,source_loader_sha256=sha256(owned),stop_registers=state,mbi_address=mbi,mmap_address=address,
                e820_sha256=sha256(run/'e820.bin'),memory_size_summary=summary,e820=rows,
                sony_bytes_loaded=False,sony_instructions_executed=0,own_loader_instructions_executed=0,
                stopped_before_own_loader=True)
            session.qmp('quit');session.proc.wait(timeout=3)
    finally:
        done.set();guard.join(timeout=1);session.close()
        if conn:conn.close()
        listener.close()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
    report['qemu_exit_code']=session.proc.poll();write_json(run/'report.json',report)
    for name in ('report.json','launch.json','qmp.json','gdb-transcript.json','stderr.log','memory-tree.txt','roms.txt','e820.bin','multiboot-info.bin'):
        source=run/name
        if source.exists():(output/('ram-'+name)).write_bytes(source.read_bytes())
    print(json.dumps(report,indent=2))


if __name__=='__main__':main()
