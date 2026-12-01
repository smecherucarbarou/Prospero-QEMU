"""Original lab transaction ABI. Representation shared with observed six fields only.

No Sony service, mailbox, PSP, TMR ownership or authorization is implemented.
Unknown original semantics deliberately retain offset-based names.
"""
from dataclasses import dataclass
import struct
from .memory import MemoryFault
from .state import Outcome,Result

DESCRIPTOR=0x4c480003
COMMITTED=0x4c414201  # Our lab marker, explicitly not Sony completion status.
ERR_TRANSACTION=0x1006
ERR_ALIGNMENT=0x1007
LAYOUT=struct.Struct('<IIIIQQ')


@dataclass(frozen=True)
class Descriptor32:
    size: int
    word04: int
    word08: int
    opaque0c: int
    word10: int
    word18: int

    def serialize(self):
        values=(self.size,self.word04,self.word08,self.opaque0c,self.word10,self.word18)
        for value,width in zip(values,(32,32,32,32,64,64)):
            if type(value) is not int or not 0<=value<1<<width:raise ValueError('Descriptor field width')
        return LAYOUT.pack(*values)

    @classmethod
    def parse(cls,data):
        if not isinstance(data,bytes) or len(data)!=LAYOUT.size:raise ValueError('Descriptor must contain exactly 32 bytes')
        return cls(*LAYOUT.unpack(data))


def process(state,memory):
    """Plan one atomic bounded fill; RDX=1 deliberately fails after live staging.

    RCX is a guest physical descriptor address. word08=1 is our fill operation;
    word10/18 are our owned physical target/length. opaque0c is never interpreted.
    Rejected and rolled-back requests have no committed guest-memory effects.
    """
    r=state.registers;pointer=r['rcx']
    try:
        if pointer&31:raise MemoryFault(ERR_ALIGNMENT,'Lab descriptor requires 32-byte alignment')
        memory.validate(pointer,32,write=True)
        d=Descriptor32.parse(memory.read(pointer,32))
        if d.size!=32 or d.word04!=0 or r['rdx'] not in (0,1) or r['rsi']>255:
            raise MemoryFault(0x1005,'Invalid lab descriptor/header/mode/byte')
        if d.word08!=1:return Result(Outcome.UNSUPPORTED,0x1003,reason='Unsupported original-lab descriptor operation')
        memory.validate(d.word10,d.word18,write=True)
        if d.word10<pointer+32 and pointer<d.word10+d.word18:
            raise MemoryFault(0x1005,'Descriptor/payload alias rejected')
        if r['rdx']==1:return Result(Outcome.ERROR,ERR_TRANSACTION,reason='Injected lab failure; staged payload and ledger rolled back')
        writes=memory.fill_plan(d.word10,d.word18,r['rsi'])+(dict(address=pointer+4,bytes_hex=struct.pack('<I',COMMITTED).hex()),)
        return Result(Outcome.HANDLED,0,writes=writes)
    except MemoryFault as exc:return Result(Outcome.ERROR,exc.status,reason=str(exc))
