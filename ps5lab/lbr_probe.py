"""Own guest branch-history oracle and bounded CPU migration/reset probes."""
import json
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import threading
import time

from .boot import validate_profile
from .gdb_remote import Remote
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json

CPU = 'EPYC,x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on,x-ps5lab-amd-lbr=on'
NAMES = ('checkpoint restored reset_ready ap_entry jmp_from jmp_to jcc_from jcc_to '
         'keep_from keep_to loop_from loop_to call_from call_to ret_from ret_to '
         'indirect_from indirect_to exc_prev_from exc_prev_to gp_site gp_first '
         'nested_site gp_second db_prev_from db_prev_to icebp_site db_handler '
         'after_icebp int_prev_from int_prev_to int_site int_handler after_int '
         'int_iret ap_from ap_to').split()


def build():
    output = ROOT/'build/lbr-probe'; output.mkdir(parents=True, exist_ok=True)
    m = validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    constants = {k.upper(): int(v) for k, v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base']>>39)&511, DMAP_PDPT=(m['dmap_base']>>30)&511, KERNEL_BYTES=0)
    commands = []
    for source, role in (('guest/smp/ap-start.asm','ap-start'), ('guest/boot/lbr-probe.asm','kernel'),
                         ('guest/boot/loader.asm','loader')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv = [tool('nasm',[]),'-Werror','-f','bin',
                '-I',str(output)+'/', '-I',str(ROOT/'guest/smp')+'/',str(ROOT/source),'-o',str(output/f'{role}.bin')]
        subprocess.run(argv, check=True, capture_output=True, timeout=15); commands.append(argv)
        if role=='kernel': constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes()
    offset=m['kernel_entry']-m['kernel_va']
    assert struct.unpack_from('<Q',raw,offset+8)[0]==0x3142524c354c5053
    labels=dict(zip(NAMES,struct.unpack_from('<'+len(NAMES)*'Q',raw,offset+16)))
    write_json(output/'build.json',dict(commands=commands,labels=labels,
        source_hashes={s:sha256(ROOT/s) for s in ('guest/boot/lbr-probe.asm','guest/smp/ap-start.asm',
            'guest/boot/loader.asm','ps5lab/lbr_probe.py')}))
    return output,labels


def snapshots(raw):
    assert len(raw)==0x500
    return [list(struct.unpack_from('<5Q',raw,0x100+i*40)) for i in range(22)]


def check_history(raw, labels):
    rows=snapshots(raw); checks={}
    def pair(name): return [labels[name+'_from'],labels[name+'_to']]
    checks['reset_zero']=rows[0]==[0]*5
    checks['inert_pbi_readback']=rows[1]==[0x3c,0,0,0,0]
    checks['invalid_writes_and_unknown_sony_gp']=struct.unpack_from('<I',raw,12)[0]==21
    checks['rejected_writes_preserve_state']=rows[2]==rows[1]
    for number,name in ((3,'jmp'),(4,'jcc'),(5,'keep'),(6,'loop'),(7,'call'),(8,'ret'),(9,'indirect')):
        checks[name+'_history']=rows[number]==[0x3d,*pair(name),0,0]
    checks['gp_preceding_branch_and_delivery']=rows[10]==[0x3d,labels['gp_site'],labels['gp_first'],*pair('exc_prev')]
    checks['nested_gp_history']=rows[11]==[0x3d,labels['nested_site'],labels['gp_second'],labels['gp_site'],labels['gp_first']]
    checks['nested_iret_preserves_lastint']=rows[12][3:]==rows[13][3:]==rows[11][3:]
    checks['icebp_freezes_records_clears_lbr']=rows[14]==[0x3c,*pair('db_prev'),*rows[13][3:]]
    checks['db_iret_while_disabled_no_update']=rows[15]==rows[14]
    checks['int3_history']=rows[16]==[1,labels['int_site'],labels['int_handler'],*pair('int_prev')]
    checks['iret_history']=rows[17]==[1,labels['int_iret'],labels['after_int'],*pair('int_prev')]
    checks['ap_reset_isolated']=rows[18]==[0]*5
    checks['ap_branch_isolated']=rows[19]==[1,*pair('ap'),0,0]
    checks['bsp_control_and_exception_history_preserved']=rows[20][0]==0x3c and rows[20][3:]==pair('int_prev')
    return dict(passed=all(checks.values()),checks=checks,snapshots=rows)


def endpoint():
    sock=socket.socket();sock.bind(('127.0.0.1',0));port=sock.getsockname()[1];sock.close();return port


def args(build, listener, *, cpu=CPU, incoming=False):
    result=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',cpu,'-m','768','-smp','2',
        '-nodefaults','-nic','none','-display','none','-monitor','none','-serial','none','-S',
        '-kernel',str(build/'loader.bin'),'-initrd',str(build/'kernel.bin'),
        '-device',f'loader,file={build/"ap-start.bin"},addr=0x10000,force-raw=on',
        '-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=gdb,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:gdb']
    if incoming: result+=['-incoming','defer']
    return result


class Probe:
    def __init__(self,qemu,build,label,**options):
        self.run=new_run(label); self.listener=socket.socket(); self.listener.bind(('127.0.0.1',0))
        self.listener.listen(1);self.listener.settimeout(15)
        for name in ('kernel.bin','loader.bin','ap-start.bin','build.json','layout.inc'):
            shutil.copy2(build/name,self.run/name)
        self.session=QemuSession(str(Path(qemu).resolve()),self.run,args(self.run,self.listener,**options),qtest=True)
        self.done=threading.Event(); self.conn=None;self.remote=None
    def __enter__(self):
        try:self.session.__enter__()
        except BaseException:
            self.listener.close();raise
        self.guard=threading.Timer(50,self.session.proc.kill);self.guard.daemon=True;self.guard.start()
        self.conn,_=self.listener.accept();self.conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
        self.remote=Remote(self.conn);self.remote.command('qSupported:xmlRegisters=i386');return self
    def stop_at(self,address):
        r=self.remote;assert r.command(f'Z1,{address:x},1')=='OK'
        signal=r.command('c');state=r.architectural_registers()
        assert signal.startswith(('T05','S05')) and state['rip']==address,(hex(address),state)
        r.command(f'z1,{address:x},1');return state
    def read(self): return self.remote.memory(0x60000,0x500)
    def __exit__(self,*exc):
        self.guard.cancel();self.session.close()
        if self.remote:write_json(self.run/'gdb-transcript.json',self.remote.log)
        if self.conn:self.conn.close()
        self.listener.close()


def migration(source,destination):
    port=endpoint();uri=f'tcp:127.0.0.1:{port}'
    destination.session.qmp('migrate-incoming',{'uri':uri})
    source.session.qmp('migrate',{'uri':uri})
    deadline=time.monotonic()+10
    while time.monotonic()<deadline:
        state=source.session.qmp('query-migrate')
        if state['status'] in ('failed','cancelled'):return state
        if state['status']=='completed':
            if destination.session.proc.poll() is not None:
                return dict(status='failed',destination_exit=destination.session.proc.returncode,source=state)
            try:
                status=destination.session.qmp('query-status')
            except (RuntimeError,ConnectionError):
                return dict(status='failed',destination_disconnected=True,source=state)
            if status['status']!='inmigrate':return state
        time.sleep(.02)
    raise TimeoutError('Bounded migration exceeded ten seconds')


def run(qemu):
    build_dir,labels=build();report=dict(passed=False,qemu_sha256=sha256(qemu),labels=labels,sony_bytes_loaded=False)
    with Probe(qemu,build_dir,'lbr-history') as source:
        report['source_run']=str(source.run)
        try:
            report['checkpoint_registers']=source.stop_at(labels['checkpoint'])
            raw=source.read();(source.run/'mailbox.bin').write_bytes(raw)
            report['history']=check_history(raw,labels)
            if not report['history']['passed']:raise ValueError('Branch-history oracle mismatch')
            source.session.qmp('cont')
            source.session.qmp('stop')
            with Probe(qemu,build_dir,'lbr-migration',incoming=True) as destination:
                report['destination_run']=str(destination.run)
                report['migration']=migration(source,destination)
                assert report['migration']['status']=='completed'
                destination.session.qtest('writel 0x60014 1')
                report['restored_registers']=destination.stop_at(labels['restored'])
                restored=destination.read();(destination.run/'mailbox.bin').write_bytes(restored)
                report['migration_state_preserved']=snapshots(restored)[21]==snapshots(raw)[20]
                # Both CPU controls and all four diagnostic values must reset.
                r=destination.remote;assert r.command(f'Z1,{labels["reset_ready"]:x},1')=='OK'
                destination.session.qmp('system_reset')
                # QMP acknowledges the request before the main-loop reset.
                # Synchronize on the reset PC before sending RSP continue.
                deadline=time.monotonic()+3
                while time.monotonic()<deadline:
                    pc=r.architectural_registers()['rip']
                    if pc==0xfff0:break
                    time.sleep(.01)
                assert pc==0xfff0,hex(pc)
                signal=r.command('c');state=r.architectural_registers()
                assert state['rip']==labels['reset_ready'],state
                reset=destination.read();(destination.run/'reset-mailbox.bin').write_bytes(reset)
                report['system_reset_zero']=snapshots(reset)[0]==[0]*5
                report['reset_registers']=state
            report['passed']=report['migration_state_preserved'] and report['system_reset_zero']
        except Exception as exc: report['error']=f'{type(exc).__name__}: {exc}'
        write_json(source.run/'report.json',report)
    return report


def migration_mismatches(qemu):
    build_dir,_=build();cases=[]
    for before,after in ((True,False),(False,True)):
        cpu=lambda on: CPU.replace('amd-lbr=on','amd-lbr='+('on' if on else 'off'))
        with Probe(qemu,build_dir,'lbr-migrate-mismatch-source',cpu=cpu(before)) as source:
            with Probe(qemu,build_dir,'lbr-migrate-mismatch-dest',cpu=cpu(after),incoming=True) as dest:
                outcome=migration(source,dest)
                dest.session.close()
                diagnostic=(dest.run/'stderr.log').read_text(errors='replace')
                expected=('Incompatible experimental AMD LBR migration configuration' if before
                          else 'Missing experimental AMD LBR migration state')
                cases.append(dict(source_enabled=before,destination_enabled=after,outcome=outcome,
                    source_run=str(source.run),destination_run=str(dest.run),
                    diagnostic=expected,passed=outcome['status']=='failed' and expected in diagnostic))
    return dict(passed=all(c['passed'] for c in cases),cases=cases)
