"""Bounded authored CPU accesses versus the independent captured-page walker."""
import json
import argparse
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import threading

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,QemuSession,new_run,sha256,tool,write_json
from ps5lab.gdb_remote import Remote
from ps5lab.early_paging import PhysicalCapture,walk_range
from ps5lab.sony_msr_probe import QEMU

OUT=ROOT/'evidence/globe700-mpbs/paging-guest'


def main():
    global OUT
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,default=OUT)
    OUT=parser.parse_args().output.resolve()
    if (OUT/'report.json').exists():raise FileExistsError('Preserving earlier probe; select a new --output directory')
    OUT.mkdir(parents=True,exist_ok=True);build=ROOT/'build/early-paging';build.mkdir(exist_ok=True)
    source=ROOT/'guest/boot/paging-probe.asm';binary=build/'paging.bin'
    subprocess.run([tool('nasm',[]),'-Werror','-f','bin',str(source),'-o',str(binary)],check=True,timeout=20)
    raw=binary.read_bytes();assert raw[32:40]==b'PAGING01'
    checkpoint,complete,count=struct.unpack_from('<QQI',raw,40);assert count==11
    run=new_run('early-paging-own');(run/'guest.bin').write_bytes(raw)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu','EPYC,x-ps5lab-strict-msr=on',
        '-m','512','-smp','1','-nodefaults','-nic','none','-display','none','-monitor','none','-serial','none',
        '-no-reboot','-no-shutdown','-S','-kernel',str(run/'guest.bin'),'-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    report=dict(passed=False,sony_bytes_loaded=False,qemu_sha256=sha256(QEMU),guest_source_sha256=sha256(source),run_dir=str(run))
    remote=None;conn=None
    try:
        with QemuSession(str(QEMU),run,args) as session:
            guard=threading.Timer(20,session.proc.kill);guard.daemon=True;guard.start()
            try:
                conn,_=listener.accept();conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
                remote=Remote(conn);remote.command('qSupported:xmlRegisters=i386')
                def stop(address):
                    assert remote.command(f'Z1,{address:x},1')=='OK'
                    signal=remote.command('c');state=remote.architectural_registers()
                    assert signal.startswith(('T05','S05')) and state['rip']==address
                    remote.command(f'z1,{address:x},1');return state
                before=stop(checkpoint)
                session.qmp('pmemsave',dict(val=0x200000,size=0x6000,filename=str(run/'tables-before.bin')))
                scope=(run/'qemu-trace.log').stat().st_size
                after=stop(complete);mailbox=remote.memory(0x60000,4096);(run/'mailbox.bin').write_bytes(mailbox)
                session.qmp('pmemsave',dict(val=0x200000,size=0x6000,filename=str(run/'tables-after.bin')))
                assert mailbox[:8]==b'PAGING01' and struct.unpack_from('<II',mailbox,8)==(11,1)
                rows=[dict(zip(('va','kind','vector','error','cr2','value','fault_rip','access_rip','cr3','rsp'),
                    struct.unpack_from('<10Q',mailbox,0x100+n*80))) for n in range(11)]
                capture=PhysicalCapture([(0x200000,(run/'tables-before.bin').read_bytes())]);comparisons=[];disagreements=[]
                for index,row in enumerate(rows):
                    access={1:'read',2:'write',3:'execute'}[row['kind']]
                    result=walk_range(capture.read,row['va'],1 if access=='execute' else 8,before,40,access=access)
                    fault=next((p['walk'] for p in result['parts'] if not p['walk']['access_allowed']),None)
                    assert row['cr3']==before['cr3']==after['cr3'] and row['rsp']==0x70000
                    if fault:
                        if (row['vector'],row['error'])!=(fault['exception'],fault['error_code']):
                            # Retain the architectural expectation. Upstream TCG
                            # currently clears P on reserved-entry #PF; do not
                            # alter our walker just to manufacture agreement.
                            assert index==6 and fault['status']=='reserved_bit'
                            assert (row['vector'],row['error'],fault['error_code'])==(14,8,9)
                            disagreements.append(dict(index=index,predicted_error=9,observed_error=8,
                                reason='TCG reserved-bit fault lacks P bit; source excp_helper.c do_fault_rsvd',
                                sony_hardware_behavior_established=False))
                        assert row['fault_rip']==(row['va'] if access=='execute' else row['access_rip'])
                        assert row['cr2']==(fault['virtual_address'] if row['vector']==14 else 0)
                    else:assert row['vector']==row['error']==row['cr2']==0
                    comparisons.append(dict(index=index,observed=row,prediction=result,passed=True))
                assert rows[0]['value']==0x1122334455667788 and rows[2]['value']==0x1020304050607080
                assert rows[9]['value']==0xcafebabedeadbeef
                assert remote.memory(0xffff800000000000,8)==remote.memory(0x600000,8)==struct.pack('<Q',rows[1]['value'])
                session.qmp('quit');session.proc.wait(timeout=3)
                trace=(run/'qemu-trace.log').read_bytes()[scope:].decode(errors='replace')
                vectors=[int(v,16) for v in re.findall(r'v=([0-9a-f]+) e=',trace)]
                assert vectors==[r['vector'] for r in rows if r['vector']],vectors
                report.update(passed=not disagreements,crosscheck_completed=True,
                    architectural_agreement=not disagreements,architectural_disagreements=disagreements,
                    reserved_error_policy='Intel SDM RSVD implies P=1; AMD Sony hardware not independently measured. Observed TCG reports 8, not 9.',
                    cases_with_exact_agreement=11-len(disagreements),
                    registers_before=before,registers_after=after,
                    comparisons=comparisons,actual_exception_vectors=vectors,trace_scope_bytes=scope,
                    guest_ram_bytes=512<<20,no_debugger_register_or_memory_writes=True,
                    actual_cpu_accesses_verified=11,page_walk_1g_and_5level_hardware_tested=False)
            finally:guard.cancel()
    finally:
        if remote:write_json(run/'gdb-transcript.json',remote.log)
        if conn:conn.close()
        listener.close()
        for name in ('mailbox.bin','tables-before.bin','tables-after.bin','launch.json','qemu-trace.log','qmp.json','gdb-transcript.json','stderr.log'):
            if (run/name).exists():(OUT/name).write_bytes((run/name).read_bytes())
        write_json(OUT/'report.json',report)
    print(json.dumps(dict(completed=report['crosscheck_completed'],architectural_agreement=report['architectural_agreement'],
        exact_cases=report['cases_with_exact_agreement'],disagreements=report['architectural_disagreements'],run_dir=str(run))))


if __name__=='__main__':main()
