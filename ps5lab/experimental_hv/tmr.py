"""Authored TMR sequencing policy for the existing mailbox execution service."""
from dataclasses import dataclass
from enum import IntEnum
import struct

from .mailbox import MailboxState
from .memory import GuestMemory, Region, MemoryFault
from .state import Result, Outcome


class TmrPhase(IntEnum):
    UNINITIALIZED = 0
    PREPARED = 1
    VALIDATED = 2
    SUBMITTED = 3
    AWAITING_COMPLETION = 4
    COMPLETED = 5
    FAILED = 6
    ROLLED_BACK = 7
    UNSUPPORTED_PLATFORM_OPERATION = 8


# Fixture-owned RAM only. The last 64 KiB is backed RAM with no lab owner.
TARGET_BASE = 0x300000
TARGET_SIZE = 0x20000
PROTECTED = ((0x80000, 0xb000), (0x68000, 0x2000))
LEDGER = struct.Struct('<9Q')


def contract():
    """Describe the existing lab policy without executing a service."""
    from .mailbox import MAILBOX
    return dict(selector=MAILBOX,abi_version=1,
                allocations=[dict(identifier=1,start=TARGET_BASE,length=0x10000),
                             dict(identifier=6,start=TARGET_BASE+0x10000,length=0x10000)],
                maximum_interval=TARGET_SIZE,alignment=0x10000,
                required_owner='lab-guest',protected_ranges=[list(x) for x in PROTECTED],
                states={phase.name:phase.value for phase in TmrPhase},
                completion='Caller-selected lab outcome; reservation bitmap only',
                authentic_platform_selectors=[],secure_ownership_implemented=False)


def memory_contract(reader=None):
    return GuestMemory([
        Region(0x70000, 0x1000, 'lab-guest', writable=True),
        Region(0x71000, 0x1000, 'lab-guest'),
        Region(TARGET_BASE, TARGET_SIZE, 'lab-guest', writable=True),
    ], reader)


def validate_interval(memory, address, size):
    if (type(address) is not int or type(size) is not int
            or not 0 <= address < address+size <= 1 << 64 or size > TARGET_SIZE):
        raise MemoryFault(0x1001, 'Invalid bounded TMR interval')
    if (address | size) & 0xffff:
        raise MemoryFault(0x1007, 'TMR address and length require 64 KiB alignment')
    if any(address < base+length and base < address+size for base, length in PROTECTED):
        raise MemoryFault(0x1008, 'TMR interval overlaps protected paging or VMCB allocation')
    memory.validate(address, size, write=True, limit=TARGET_SIZE)


@dataclass(frozen=True)
class TmrState(MailboxState):
    tmr_profile = True
    identifier: int = 0
    committed: int = 0
    pending: int = 0

    @classmethod
    def from_snapshot(cls, snapshot):
        return cls(*LEDGER.unpack_from(snapshot, 0x380))

    def descriptor(self, memory, pointer):
        # Reuse the existing descriptor validator with our explicit lab ID.
        from .descriptor import Descriptor32
        if pointer & 31:
            raise MemoryFault(0x1007, 'Descriptor alignment')
        memory.validate(pointer, 32, write=True)
        descriptor = Descriptor32.parse(memory.read(pointer, 32))
        if (descriptor.size, descriptor.word04, descriptor.word08, descriptor.word10, descriptor.word18) != (
                32, 0, self.identifier, self.target, self.length):
            raise MemoryFault(0x1005, 'Descriptor disagrees with prepared TMR transaction')
        if pointer < self.target+self.length and self.target < pointer+32:
            raise MemoryFault(0x1005, 'Descriptor aliases the TMR interval')
        validate_interval(memory, self.target, self.length)
        return descriptor

    def dispatch(self, state, memory):
        r = state.registers
        operation, pointer, argument = r['rdx'], r['rcx'], r['rsi']
        phase = self.phase
        try:
            if operation == 0:
                if phase not in (0, 5, 7, 8):
                    raise MemoryFault(0x1004, 'Active TMR transaction')
                if r['rdi'] not in (1, 6):
                    raise MemoryFault(0x1003, 'Unsupported lab identifier')
                validate_interval(memory, pointer, argument)
                expected = TARGET_BASE if r['rdi'] == 1 else TARGET_BASE+0x10000
                if (pointer, argument) != (expected, 0x10000):
                    raise MemoryFault(0x1005, 'Identifier must use its disjoint lab allocation')
                if self.committed & (1 << r['rdi']):
                    raise MemoryFault(0x1004, 'Identifier already has a committed lab reservation')
                return Result(Outcome.HANDLED, 0, {'r8': 1})
            if operation == 4:
                if phase != 1:
                    raise MemoryFault(0x1004, 'Descriptor validation requires preparation')
                self.descriptor(memory, pointer)
                return Result(Outcome.HANDLED, 0, {'r8': 2})
            if operation == 1:
                if phase != 2:
                    raise MemoryFault(0x1004, 'Submit requires validation')
                if argument != 0x75:
                    raise MemoryFault(0x1003, 'Unsupported lab command')
                if pointer != self.pointer or self.descriptor(memory, pointer).opaque0c != self.opaque:
                    raise MemoryFault(0x1005, 'Descriptor changed after validation')
                return Result(Outcome.HANDLED, 0, {'r8': 3})
            if operation == 5:
                if phase != 3:
                    raise MemoryFault(0x1004, 'Await requires submission')
                return Result(Outcome.HANDLED, 0, {'r8': 4})
            if operation == 2:
                if phase != 4:
                    raise MemoryFault(0x1004, 'Completion requires an awaiting transaction')
                if pointer != self.pointer or argument not in (0, 1):
                    raise MemoryFault(0x1005, 'Invalid completion request')
                if self.descriptor(memory, pointer).opaque0c != self.opaque:
                    raise MemoryFault(0x1005, 'Descriptor changed before completion')
                if argument:
                    return Result(Outcome.ERROR, 0x1006, {'r8': 6})
                return Result(Outcome.HANDLED, 0, {'r8': 5})
            if operation == 3:
                if phase not in (1, 2, 3, 4, 6):
                    raise MemoryFault(0x1004, 'Rollback requires an active transaction')
                return Result(Outcome.HANDLED, 0, {'r8': 7})
            if phase in (0, 5, 7, 8):
                return Result(Outcome.UNSUPPORTED, 0x1003, {'r8': 8})
            raise MemoryFault(0x1003, 'Unsupported operation while transaction active')
        except MemoryFault as exc:
            return Result(Outcome.ERROR, exc.status, {'r8': phase}, reason=str(exc))
