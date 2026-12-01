"""Version 1 original laboratory service registry and future binding contracts."""
from dataclasses import dataclass,asdict
from .state import Outcome,Result
from .memory import MemoryFault

ABI_VERSION=1
CAPABILITIES=0x4c480001
MEMORY_FILL=0x4c480002
UNSUPPORTED=0x4c4800ff
ERR_RANGE=0x1001
ERR_PERMISSION=0x1002
ERR_UNSUPPORTED=0x1003
ERR_STATE=0x1004
ERR_ARGUMENT=0x1005


@dataclass(frozen=True)
class ServiceSpec:
    selector: int
    name: str
    inputs: tuple
    output_registers: tuple
    memory_access: str
    allowed_side_effects: str
    preconditions: str
    postconditions: str
    errors: tuple
    backend_handler: str
    namespace: str='original-laboratory'
    evidence: str='This repository authored ABI v1; not a Sony service'
    memory_ranges: tuple=()
    fixed_memory_ranges: tuple=()
    indirect_memory_ranges: tuple=()


class Registry:
    def __init__(self, *, sony_tmr=False, sony_cpuid=False):self.bindings={};self.sony_tmr=sony_tmr;self.sony_cpuid=sony_cpuid
    def register(self,spec,handler):
        sony=self.sony_tmr and spec.selector in (0x14,0x15) and spec.namespace=='experimental-sony-tmr'
        sony=sony or (self.sony_cpuid and spec.selector==0x1f and spec.namespace=='experimental-sony-cpuid')
        if spec.selector==0x14 and not sony:raise ValueError('Sony selector 0x14 remains unsupported')
        if not sony and (spec.namespace!='original-laboratory' or not 0x4c480000<=spec.selector<=0x4c48ffff):
            raise ValueError('A separate validated platform backend is required')
        if spec.selector in self.bindings:raise ValueError('Duplicate selector')
        if not set(spec.output_registers)<= {'rax','r8'} or 'rax' not in spec.output_registers:raise ValueError('Unsupported register ABI')
        self.bindings[spec.selector]=(spec,handler)
    def describe(self):return [asdict(spec) for spec,_ in self.bindings.values()]
    def assembly_dispatch(self):
        lines=[]
        for spec,_ in self.bindings.values():
            if spec.backend_handler not in ('hv_capabilities','hv_memory_fill','hv_unsupported','hv_descriptor','hv_mailbox'):raise ValueError('No executed backend binding')
            lines +=[f'cmp qword [VMCB+0x5f8],{spec.selector:#x}',f'je {spec.backend_handler}']
        return '\n'.join(lines+['jmp hv_unsupported'])+'\n'


def laboratory_registry(*,descriptors=False,mailbox=None):
    registry=Registry()
    def capabilities(state,memory):return Result(Outcome.HANDLED,0,{'r8':3 | (4 if descriptors else 0) | (8 if mailbox is not None else 0)})
    def fill(state,memory):
        r=state.registers
        try:writes=memory.fill_plan(r['rcx'],r['rdx'],r['rsi'])
        except MemoryFault as exc:return Result(Outcome.ERROR,exc.status,reason=str(exc))
        return Result(Outcome.HANDLED,0,writes=writes)
    def unsupported(state,memory):return Result(Outcome.UNSUPPORTED,ERR_UNSUPPORTED,reason='Defined unsupported laboratory service')
    common=dict(preconditions='CPL0 authored SVM guest; exact VMMCALL site; RBX=ABI version 1',errors=(ERR_RANGE,ERR_PERMISSION,ERR_UNSUPPORTED,ERR_STATE,ERR_ARGUMENT))
    registry.register(ServiceSpec(CAPABILITIES,'query-capabilities',('rax','rbx'),('rax','r8'),'none','RAX and R8 only',
        postconditions='RAX=0; R8 bits 0/1 advertise query/fill, opt-in bits 2/3 descriptor/mailbox; remaining state preserved',backend_handler='hv_capabilities',**common),capabilities)
    registry.register(ServiceSpec(MEMORY_FILL,'fill-owned-memory',('rax','rbx','rcx','rdx','rsi'),('rax',),'write owned RCX..RCX+RDX',
        'At most 256 owned writable bytes; no writes on error',postconditions='RAX=0 and exact repeated RSI byte, or explicit lab error',backend_handler='hv_memory_fill',
        memory_ranges=(('rcx','rdx','write','lab-guest',256),),**common),fill)
    registry.register(ServiceSpec(UNSUPPORTED,'defined-unsupported',('rax','rbx'),('rax',),'none','RAX only',
        postconditions='RAX=0x1003; no guest-memory write',backend_handler='hv_unsupported',**common),unsupported)
    if descriptors:
        from .descriptor import DESCRIPTOR,process
        registry.register(ServiceSpec(DESCRIPTOR,'atomic-descriptor-fill',('rax','rbx','rcx','rdx','rsi'),('rax',),
            'Read/write 32-byte aligned owned descriptor; owned writable target from +0x10/+0x18',
            'Commit exact bounded fill and lab marker at +4; opaque +0x0c preserved; rollback restores payload and private ledger',
            postconditions='RAX=0 and marker 0x4c414201 on commit; RDX=1 yields 0x1006 after real staging/rollback; errors never commit',
            backend_handler='hv_descriptor',fixed_memory_ranges=(('rcx',4,4,'write','lab-guest'),),
            indirect_memory_ranges=(('rcx',16,24,'write','lab-guest',256),),
            **dict(common,errors=common['errors']+(0x1006,0x1007))),process)
    if mailbox is not None:
        from .mailbox import MAILBOX
        tmr = getattr(mailbox,'tmr_profile',False)
        registry.register(ServiceSpec(
            MAILBOX, 'tmr-sequencing' if tmr else 'mailbox-sequencing',
            ('rax','rbx','rcx','rdx','rsi','rdi') if tmr else ('rax','rbx','rcx','rdx','rsi'), ('rax','r8'),
            'Validate owned writable payload; read aligned owned writable descriptor',
            'Authored host ledger only; no descriptor or payload writes',
            postconditions=('Explicit TMR phase in R8; completion commits a lab reservation; rollback restores the prior bitmap'
                            if tmr else 'Explicit phase in R8 and status in RAX; completion and rollback clear the ledger'),
            backend_handler='hv_mailbox', **dict(common, errors=common['errors']+(0x1006,0x1007,0x1008) if tmr else common['errors']+(0x1006,0x1007))),
            mailbox.dispatch)
    return registry
