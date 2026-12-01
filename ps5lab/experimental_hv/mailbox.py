"""Read-only oracle for the authored, single-transaction mailbox fixture."""
from dataclasses import dataclass
from enum import IntEnum
import struct

from .descriptor import Descriptor32, ERR_ALIGNMENT, ERR_TRANSACTION, LAYOUT
from .memory import MemoryFault
from .services import ERR_ARGUMENT, ERR_STATE, ERR_UNSUPPORTED
from .state import Outcome, Result


MAILBOX = 0x4C480004
COMMAND = 0x75
IDENTIFIER = 1
LEDGER_OFFSET = 0x380
LEDGER = struct.Struct('<6Q')


class Operation(IntEnum):
    PREPARE = 0
    SUBMIT = 1
    POLL = 2
    ROLLBACK = 3


class Phase(IntEnum):
    IDLE = 0
    PREPARED = 1
    PENDING = 2
    COMPLETED = 3  # Returned to caller; ledger is already idle.
    FAILED = 4


@dataclass(frozen=True)
class MailboxState:
    phase: int = Phase.IDLE
    target: int = 0
    length: int = 0
    pointer: int = 0
    command: int = 0
    opaque: int = 0

    @classmethod
    def from_snapshot(cls, snapshot):
        return cls(*LEDGER.unpack_from(snapshot, LEDGER_OFFSET))

    def descriptor(self, memory, pointer):
        if pointer & (LAYOUT.size - 1):
            raise MemoryFault(ERR_ALIGNMENT, 'Descriptor requires 32-byte alignment')
        memory.validate(pointer, LAYOUT.size, write=True)
        descriptor = Descriptor32.parse(memory.read(pointer, LAYOUT.size))
        if (descriptor.size, descriptor.word04, descriptor.word08,
                descriptor.word10, descriptor.word18) != (
                LAYOUT.size, 0, IDENTIFIER, self.target, self.length):
            raise MemoryFault(ERR_ARGUMENT, 'Descriptor does not match the prepared request')
        if pointer < self.target + self.length and self.target < pointer + LAYOUT.size:
            raise MemoryFault(ERR_ARGUMENT, 'Descriptor and payload overlap')
        return descriptor

    def dispatch(self, state, memory):
        r = state.registers
        operation, pointer, argument = r['rdx'], r['rcx'], r['rsi']
        phase = self.phase
        try:
            if operation == Operation.PREPARE:
                if phase != Phase.IDLE:
                    raise MemoryFault(ERR_STATE, 'Mailbox already has a request')
                memory.validate(pointer, argument, write=True)
                return Result(Outcome.HANDLED, 0, {'r8': Phase.PREPARED})
            if operation == Operation.SUBMIT:
                if phase != Phase.PREPARED:
                    raise MemoryFault(ERR_STATE, 'Submit requires preparation')
                if argument != COMMAND:
                    return Result(Outcome.UNSUPPORTED, ERR_UNSUPPORTED, {'r8': phase})
                self.descriptor(memory, pointer)
                return Result(Outcome.HANDLED, 0, {'r8': Phase.PENDING})
            if operation == Operation.POLL:
                if phase != Phase.PENDING:
                    raise MemoryFault(ERR_STATE, 'Poll requires a pending command')
                if argument not in (0, 1) or pointer != self.pointer:
                    raise MemoryFault(ERR_ARGUMENT, 'Wrong poll mode or descriptor pointer')
                if self.descriptor(memory, pointer).opaque0c != self.opaque:
                    raise MemoryFault(ERR_ARGUMENT, 'Descriptor changed after submission')
                if argument == 1:
                    return Result(Outcome.ERROR, ERR_TRANSACTION, {'r8': Phase.FAILED})
                return Result(Outcome.HANDLED, 0, {'r8': Phase.COMPLETED})
            if operation == Operation.ROLLBACK:
                if phase not in (Phase.PREPARED, Phase.PENDING, Phase.FAILED):
                    raise MemoryFault(ERR_STATE, 'Rollback requires an active request')
                return Result(Outcome.HANDLED, 0, {'r8': Phase.IDLE})
            return Result(Outcome.UNSUPPORTED, ERR_UNSUPPORTED, {'r8': phase})
        except MemoryFault as exc:
            return Result(Outcome.ERROR, exc.status, {'r8': phase}, reason=str(exc))
