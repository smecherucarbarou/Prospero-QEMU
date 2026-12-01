"""Architectural boundary state and explicit results, independent of transport."""
from dataclasses import dataclass,field
from enum import Enum
from ..early_paging import canonical


class Outcome(str,Enum):
    HANDLED='handled'
    ERROR='documented-lab-error'
    UNSUPPORTED='unsupported'
    INVALID_STATE='invalid-guest-state'
    EXCEPTION='architectural-exception-required'


@dataclass(frozen=True)
class Result:
    outcome: Outcome
    status: int|None=None
    outputs: dict=field(default_factory=dict)
    writes: tuple=()
    exception: int|None=None
    reason: str=''

    @property
    def resumable(self):return self.outcome in (Outcome.HANDLED,Outcome.ERROR,Outcome.UNSUPPORTED)


@dataclass(frozen=True)
class GuestState:
    registers: dict
    exit_reason: int
    opcode: bytes
    configured_rip: int
    origin: str='authored-lab-guest'

    def validation_error(self):
        r=self.registers
        if self.origin!='authored-lab-guest':return 'No platform execution backend is authorized'
        if not {'rip','cs','cr3','cr0','cr4','efer','rax','rbx','rcx','rdx','rsi','rsp','r8'}<=r.keys():return 'Missing architectural registers'
        if self.exit_reason!=0x81:return 'Unexpected SVM exit reason'
        if any(type(v) is not int or not 0<=v<1<<64 for v in r.values()):return 'Invalid register width'
        if r['rip']!=self.configured_rip or not canonical(r['rip']) or self.opcode!=bytes.fromhex('0f01d9'):
            return 'Call-site/instruction mismatch'
        if r['cs']&3 or r['cr3']&0xfff or not r['cr0']&0x80000001==0x80000001 or not r['cr4']&0x20 or r['efer']&0x500!=0x500:
            return 'Invalid lab privilege/paging context'
        return None

    def apply(self,result):
        if not result.resumable:raise ValueError('Non-resumable result')
        if result.status is None:raise ValueError('Missing explicit status')
        after=dict(self.registers,rip=self.registers['rip']+3,rax=result.status)
        for reg,value in result.outputs.items():
            if reg not in ('r8',):raise ValueError('Undeclared output register')
            after[reg]=value
        return after
