"""Bounded SVM fixture control, reusing QEMU/RSP, observer and effect oracle."""
import socket
import threading
from pathlib import Path
from ..gdb_remote import Remote
from ..globe_handoff_probe import decoder
from ..harness import QemuSession,write_json,sha256
from ..pmap_batch import difference
from ..sony_msr_probe import EXPERIMENT_CPU
from ..vmmcall_hle_probe import REGIONS
from ..x86_effects import predict,verify


class Execution:
    def __init__(self,qemu,run,manifest):
        self.run=run;self.manifest=manifest;self.kernel=(run/'kernel.bin').read_bytes();self.md=decoder()
        self.steps=[];self.snapshots={};self.remote=None;self.conn=None;self.guard=None
        self.listener=socket.socket();self.listener.bind(('127.0.0.1',0));self.listener.listen(1);self.listener.settimeout(15)
        args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',EXPERIMENT_CPU,'-m','768','-smp','1',
            '-nodefaults','-nic','none','-display','none','-monitor','none','-serial','none','-S','-no-reboot','-no-shutdown',
            '-kernel',str(run/'loader.bin'),'-initrd',str(run/'kernel.bin'),'-d','int,guest_errors','-D','qemu-trace.log',
            '-chardev',f'socket,id=probe,host=127.0.0.1,port={self.listener.getsockname()[1]},server=off','-gdb','chardev:probe']
        self.session=QemuSession(str(Path(qemu).resolve()),run,args)
    def __enter__(self):
        try:
            self.session.__enter__();self.guard=threading.Timer(45,self.session.proc.kill);self.guard.daemon=True;self.guard.start()
            self.conn,_=self.listener.accept();self.conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            self.remote=Remote(self.conn);self.remote.command('qSupported:xmlRegisters=i386');return self
        except Exception:self.__exit__();raise
    def __exit__(self,*args):
        if self.guard:self.guard.cancel()
        self.session.close()
        if self.remote:write_json(self.run/'gdb-transcript.json',self.remote.log)
        if self.conn:self.conn.close()
        self.listener.close()
    def breakpoint(self,address,enabled=True):
        if self.remote.command(f'{"Z" if enabled else "z"}1,{address:x},1')!='OK':raise ValueError('Breakpoint refused')
    def advance(self):
        packet=self.remote.command('c');state=self.remote.architectural_registers()
        if not packet.startswith(('T05','S05')):raise ValueError('Unexpected RSP stop')
        return state
    def snapshot(self,phase):
        images=[]
        regions=REGIONS
        if self.manifest['case'].get('tmr_lab'):
            regions=REGIONS+[('tmr_ram',0x300000,0x30000),('paging',0x80000,0xb000)]
        for role,pa,size in regions:
            path=self.run/f'{phase}-{role}.bin';self.session.qmp('pmemsave',dict(val=pa,size=size,filename=str(path)))
            images.append(dict(role=role,pa=pa,size=size,path=str(path),sha256=sha256(path)))
        self.snapshots[phase]=images
    def step(self,state,phase):
        at=state['rip'];offset=at-self.manifest['kernel_va']
        if not 0<=offset<len(self.kernel)-15:raise ValueError('Escaped authored image')
        i=next(self.md.disasm(self.kernel[offset:offset+15],at,count=1))
        if self.remote.memory(at,i.size)!=bytes(i.bytes):raise ValueError('Instruction mismatch')
        cache={}
        def read(a,n):
            value=self.remote.memory(a,n);cache[(a,n)]=value;return value
        effect=predict(i,state,read)
        old=[dict(address=w['address'],bytes_hex=self.remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        packet=self.remote.command('s');after=self.remote.architectural_registers()
        if not packet.startswith(('T05','S05')):raise ValueError('Unexpected step')
        writes=[dict(address=w['address'],bytes_hex=self.remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        verify(i,state,after,lambda a,n:cache[(a,n)],writes)
        self.steps.append(dict(phase=phase,rip=at,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str,
            before=state,after=after,reads=[dict(address=a,bytes_hex=data.hex()) for (a,n),data in cache.items()],
            writes_before=old,writes_after=writes,retired=True,classification='authored-lab-hv-instruction'))
        return after
    def run_until(self,state,targets,phase,budget=1200):
        for _ in range(budget):
            if state['rip'] in targets:return state
            state=self.step(state,phase)
        raise ValueError('Bounded execution exhausted')
    def differences(self):
        result={};phases=list(self.snapshots)
        for first,last in zip(phases,phases[1:]):
            edits=[]
            for a,b in zip(self.snapshots[first],self.snapshots[last]):
                edits.extend(dict(role=a['role'],**e) for e in difference(a['pa'],Path(a['path']).read_bytes(),Path(b['path']).read_bytes()))
            result[first+'->'+last]=edits
        return result
