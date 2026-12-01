"""Opt-in Sony call-site HLE. Host reservations only; never PSP ownership.

RSP substitutes the two exact VMMCALL sites and command-0x75 helper entry.
No SVM exit is claimed. All original code and paging backing stay intact.
"""
from dataclasses import replace, asdict
from types import SimpleNamespace
from .tmr import TmrState, TmrPhase
from .descriptor import Descriptor32
from .memory import MemoryFault, GuestMemory, Region
from .services import Registry, ServiceSpec
from .state import Result, Outcome
from ..x86_effects import Dependency


class SonyTransaction(TmrState):
    def descriptor(self, memory, pointer):
        if pointer & 31: raise MemoryFault(0x1007, 'Descriptor alignment')
        d=Descriptor32.parse(memory.read(pointer,32))
        if (d.size,d.word04,d.word08,d.word10,d.word18)!=(32,0,self.identifier,self.target,self.length):
            raise MemoryFault(0x1005,'Sony descriptor disagrees with reservation')
        return d


class SonyTmrHle:
    def __init__(self, ram=None):
        self.ram=ram
        self.transaction=SonyTransaction()
        self.events=[]
        self.registry=Registry(sony_tmr=True)
        for selector,name in ((0x14,'reserve'),(0x15,'compensate')):
            self.registry.register(ServiceSpec(selector,name,('rbx','rcx','rdx'),('rax',),
                'none','host reservation only','exact original wrapper site',
                'preserve all guest state except RAX and RIP',(), 'rsp-sony-tmr',
                namespace='experimental-sony-tmr',evidence='Experimental HLE; original wrapper ABI'),self.hypercall)

    def hypercall(self, state, memory):
        r=state.registers;t=self.transaction
        if r['rax']==0x14:
            a,n=r['rcx'],r['rdx'];ident=r['rbx']
            if ident not in (1,6) or not 0<a<a+n<=0x100000000 or (a|n)&0xffff:
                raise Dependency('sony-hle-invalid-reservation',address=a,length=n,identifier=ident)
            if self.ram is not None and not any(x['type']==1 and x['base']<=a and a+n<=x['end'] for x in self.ram['e820']):
                raise Dependency('sony-hle-reservation-outside-ram',address=a,length=n)
            if t.phase not in (0,5,7) or t.committed&(1<<ident):
                raise Dependency('sony-hle-active-or-duplicate-reservation')
            self.transaction=SonyTransaction(phase=1,target=a,length=n,identifier=ident,committed=t.committed)
        else:
            if r['rbx']!=t.identifier or t.phase not in (1,2,3,4,6):
                raise Dependency('sony-hle-invalid-compensation')
            self.transaction=replace(t,phase=7,pending=0,command=0)
        return Result(Outcome.HANDLED,0)

    def apply(self, remote, before, instruction, memory):
        rip=before['rip'];t=self.transaction
        if rip not in (0xffffffff80dc24df,0xffffffff80dc24fc,0xffffffff8050b6f0):return None
        old=asdict(t);after=dict(before);detail={}
        if rip in (0xffffffff80dc24df,0xffffffff80dc24fc):
            selector=0x14 if rip==0xffffffff80dc24df else 0x15
            if instruction.bytes.hex()!='0f01d9' or before['rax']!=selector or before['cs']&3:
                raise Dependency('sony-hle-site-mismatch')
            if selector==0x14:
                from ..early_paging import inventory,PhysicalCapture
                from ..native_cr3_lab import physical_regions
                census=inventory(PhysicalCapture(physical_regions(memory)).read,
                    dict(before,cr4=before['cr4']&~((1<<20)|(1<<21))),40)
                detail['preserved_active_table_pages']=[p for p in census['table_pages'] if before['rcx']<=p<before['rcx']+before['rdx']]
            result=self.registry.bindings[selector][1](SimpleNamespace(registers=before),None)
            after.update(rax=result.status,rip=rip+3)
        else:
            if t.phase!=1 or before['rsi']!=0x75:raise Dependency('sony-hle-unrelated-mailbox')
            pointer=before['rdi'];memory.check(pointer,32)
            from ..native_cr3_lab import check_access
            check_access(memory,before,pointer,32,'read')
            raw=remote.memory(pointer,32)
            if raw!=memory.read(pointer,32):raise Dependency('sony-hle-descriptor-model-mismatch')
            cap=GuestMemory([Region(pointer,32,'lab-guest',writable=False)],lambda a,n:raw[a-pointer:a-pointer+n])
            d=t.descriptor(cap,pointer)
            phases=[]
            # Reuse TmrState validation, submit, await and completion policy.
            for op,phase in ((4,2),(1,3),(5,4),(2,5)):
                regs=dict(rdx=op,rcx=pointer,rsi=0x75 if op==1 else 0)
                result=t.dispatch(SimpleNamespace(registers=regs),cap)
                if result.status or result.outputs.get('r8')!=phase:raise Dependency('sony-hle-mailbox-policy',operation=op)
                t=replace(t,phase=phase,pointer=pointer,opaque=d.opaque0c,
                    command=0x75 if phase<5 else 0,pending=(1<<t.identifier) if phase<5 else 0,
                    committed=t.committed|((1<<t.identifier) if phase==5 else 0))
                phases.append(asdict(t))
            ret=int.from_bytes(remote.memory(before['rsp'],8),'little')
            if ret!=0xffffffff8050b682:raise Dependency('sony-hle-mailbox-return-mismatch')
            self.transaction=t
            after.update(rax=1,rip=ret,rsp=before['rsp']+8)
            detail.update(descriptor_va=pointer,descriptor_hex=raw.hex(),command=0x75,phases=phases,
                          completion='synchronous host HLE; descriptor status remains validated zero')
        # QEMU supports full G packets; retain every unmodified packet byte.
        packet=bytearray.fromhex(remote.command('g'))
        for name,index in (('rax',0),('rsp',7),('rip',16)):
            packet[index*8:index*8+8]=after[name].to_bytes(8,'little')
        if remote.command('G'+packet.hex())!='OK':raise RuntimeError('RSP register update failed')
        actual=remote.architectural_registers()
        if actual!=after:raise RuntimeError('HLE changed undeclared registers')
        event=dict(mode='experimental-sony-tmr-hle',before=before,after=actual,
            transaction_before=old,transaction_after=asdict(self.transaction),detail=detail,
            vmexit_observed=False,native_instruction_credit=0,guest_memory_writes=[])
        self.events.append(event)
        return actual
