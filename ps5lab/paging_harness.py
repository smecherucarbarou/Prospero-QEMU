"""Owned guest RAM and four-level page tables for authored QEMU fixtures."""

from dataclasses import dataclass
import struct

from .early_paging import ADDRESS_MASK, NX, PhysicalCapture, canonical, walk_range


PAGE = 4096
LEAF_SIZES = (PAGE, 1 << 21, 1 << 30)
REGISTER_NAMES = ('rax', 'rbx', 'rcx', 'rdx', 'rsi', 'rdi', 'rbp', 'rsp',
                  'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15',
                  'rip', 'rflags', 'cr0', 'cr2', 'cr3', 'cr4', 'efer')


@dataclass(frozen=True)
class Allocation:
    name: str
    start: int
    size: int

    @property
    def end(self):
        return self.start + self.size


class PagingLayout:
    def __init__(self, ram_ranges, root, table_bytes, *, physical_bits=40):
        self.ram = sorted(ram_ranges)
        if not 32 <= physical_bits <= 52 or any(
                not 0 <= start < end <= 1 << physical_bits or start % PAGE or end % PAGE
                for start, end in self.ram):
            raise ValueError('Invalid physical RAM ranges or address width')
        if any(end > nxt for (_, end), (nxt, _) in zip(self.ram, self.ram[1:])):
            raise ValueError('Overlapping usable RAM ranges')
        if not PAGE <= table_bytes <= 1 << 20:
            raise ValueError('Invalid page-table arena size')
        self.allocations = {}
        self.mappings = []
        self.payloads = {}
        self.root = root
        self.tables = bytearray(table_bytes)
        self.reserve('tables', root, table_bytes)
        self.next_table = PAGE

    def reserve(self, name, start, size, data=b''):
        region = Allocation(name, start, size)
        if not name or name in self.allocations or start % PAGE or size % PAGE or size <= 0:
            raise ValueError('Invalid or duplicate RAM allocation')
        if not any(a <= start and region.end <= b for a, b in self.ram):
            raise ValueError('Allocation outside usable guest RAM')
        if any(start < x.end and x.start < region.end for x in self.allocations.values()):
            raise ValueError('Overlapping guest RAM allocations')
        if len(data) > size:
            raise ValueError('Initialization exceeds guest RAM allocation')
        self.allocations[name] = region
        if data:
            self.payloads[name] = bytes(data)
        return region

    def map(self, va, owner, *, offset=0, size=PAGE, writable=False, user=False, executable=False):
        region = self.allocations[owner]
        pa = region.start + offset
        if (size not in LEAF_SIZES or va % size or pa % size or not 0 <= offset <= region.size - size
                or not canonical(va) or not canonical(va + size - 1)):
            raise ValueError('Invalid leaf geometry or mapping outside allocation')
        for old_va, old_pa, old_size in self.mappings:
            if va < old_va + old_size and old_va < va + size:
                raise ValueError('Overlapping virtual mappings')
            if pa < old_pa + old_size and old_pa < pa + size:
                raise ValueError('Physical mapping aliases another leaf')

        # Plan in a copy so a rejected map cannot leave a partial hierarchy.
        tables = self.tables[:]
        next_table = self.next_table
        table = 0
        leaf_shift = size.bit_length() - 1
        for shift in (39, 30, 21, 12):
            at = table + ((va >> shift) & 511) * 8
            if shift == leaf_shift:
                flags = 1 | (2 if writable else 0) | (4 if user else 0)
                flags |= (128 if size != PAGE else 0) | (0 if executable else NX)
                struct.pack_into('<Q', tables, at, pa | flags)
                break
            entry = struct.unpack_from('<Q', tables, at)[0]
            if not entry:
                if next_table >= len(tables):
                    raise ValueError('Page-table arena exhausted')
                entry = (self.root + next_table) | 7
                next_table += PAGE
                struct.pack_into('<Q', tables, at, entry)
            table = (entry & ADDRESS_MASK) - self.root

        self.tables = tables
        self.next_table = next_table
        self.mappings.append((va, pa, size))


def diagnose(regions, state, physical_bits, address, size, *, access='read', cpl=0, support_1g=True, supervisor_only=False):
    """Use the independent walker on saved physical bytes, with no QEMU process."""
    if not canonical(address, 64) or not isinstance(size, int) or size <= 0:
        raise ValueError('Invalid virtual address or access size')
    capture = PhysicalCapture(regions)
    result = walk_range(capture.read, address, size, state, physical_bits,
                        access=access, cpl=cpl, support_1g=support_1g, supervisor_only=supervisor_only)
    return dict(cr3=state['cr3'], virtual_address=address, size=size, **result)


class NativePagingExtension:
    """Transactional 4 KiB additions to owned native tables; never replace an entry.

    Existing hierarchy pages need not be contiguous with the separate zeroed arena.
    The independent architectural walker validates every proposed translation.
    """
    def __init__(self, regions, owners, state, arena, physical_bits=40):
        self.regions = regions
        self.owners = owners
        self.state = state
        self.arena = arena
        self.physical_bits = physical_bits
        self.pages = {}
        self.original = {}
        self.next_page = arena['pa']
        self.mappings = []
        if arena['pa'] % PAGE or arena['size'] % PAGE:
            raise ValueError('Unaligned private table arena')
        self.page(state['cr3'])
        if any(PhysicalCapture(regions).read(arena['pa'], arena['size'])):
            raise ValueError('Private table arena is not zero')

    def page(self, pa):
        if pa % PAGE or not any(r['pa'] <= pa and pa + PAGE <= r['pa'] + r['size'] for r in self.owners):
            raise ValueError('Page-table pointer outside explicitly owned RAM')
        if pa not in self.pages:
            self.pages[pa] = bytearray(PhysicalCapture(self.regions).read(pa, PAGE))
            self.original[pa] = bytes(self.pages[pa])
        return self.pages[pa]

    def regions_after(self):
        # Replacement pages first: PhysicalCapture rejects overlaps, so split originals.
        result = []
        for base, raw in self.regions:
            cursor = base
            for pa in sorted(p for p in self.pages if base <= p < base + len(raw)):
                if cursor < pa: result.append((cursor, memoryview(raw)[cursor-base:pa-base].toreadonly()))
                result.append((pa, bytes(self.pages[pa]))); cursor = pa + PAGE
            if cursor < base + len(raw): result.append((cursor, memoryview(raw)[cursor-base:].toreadonly()))
        return result

    def map(self, va, pa, *, writable=False, executable=False):
        if va % PAGE or pa % PAGE or not canonical(va) or not 0 <= pa < 1 << self.physical_bits:
            raise ValueError('Invalid 4 KiB mapping geometry')
        regions = self.regions_after()
        checked = diagnose(regions, self.state, self.physical_bits, va, 1,
                           access='execute' if executable else 'write' if writable else 'read')
        w = checked['parts'][0]['walk']
        for step in w['steps']: self.page(step['table_physical'])
        if w['translation_present']:
            if (not checked['allowed'] or w['physical_address'] != pa or w['effective_user']
                    or w['effective_writable'] != writable or w['effective_nx'] != (not executable)):
                raise ValueError('Mapping conflicts with valid native translation')
            return
        table = self.state['cr3']
        for shift in (39, 30, 21, 12):
            raw = self.page(table); index = (va >> shift) & 511
            entry = struct.unpack_from('<Q', raw, index * 8)[0]
            if entry:
                if not entry & 1 or shift == 12 or entry & 128 or entry & (NX | 4) or not entry & 2:
                    raise ValueError('Conflicting native entry or ancestor permissions')
                table = entry & ADDRESS_MASK
                continue
            if shift == 12:
                value = pa | 1 | (2 if writable else 0) | (0 if executable else NX)
            else:
                if self.next_page + PAGE > self.arena['pa'] + self.arena['size']:
                    raise ValueError('Private table arena exhausted')
                value = self.next_page | 3
                self.page(self.next_page); self.next_page += PAGE
            struct.pack_into('<Q', raw, index * 8, value)
            if shift != 12: table = value & ADDRESS_MASK
        proof = diagnose(self.regions_after(), self.state, self.physical_bits, va, PAGE,
                         access='execute' if executable else 'write' if writable else 'read')
        w = proof['parts'][0]['walk']
        if not proof['allowed'] or (w['physical_address'], w['effective_user'], w['effective_nx']) != (pa, False, not executable):
            raise ValueError('Independent extension walk rejected mapping')
        self.mappings.append(dict(va=va, pa=pa, size=PAGE, writable=writable, executable=executable, user=False))

    def ensure_leaf_table(self, va):
        """Back a PTE container in the reserved arena, leaving every leaf intact."""
        if va%PAGE or not canonical(va):raise ValueError('Invalid PTE-container address')
        table=self.state['cr3']
        for shift in (39,30,21):
            raw=self.page(table);offset=((va>>shift)&511)*8
            entry=struct.unpack_from('<Q',raw,offset)[0]
            if entry:
                if not entry&1 or entry&(128|4|NX) or not entry&2:
                    raise ValueError('Conflicting native PTE-container ancestor')
            else:
                if self.next_page+PAGE>self.arena['pa']+self.arena['size']:
                    raise ValueError('Private table arena exhausted')
                entry=self.next_page|3;self.page(self.next_page);self.next_page+=PAGE
                struct.pack_into('<Q',raw,offset,entry)
            table=entry&ADDRESS_MASK
        self.page(table)
        return table

    def edits(self):
        result = []
        for pa, raw in sorted(self.pages.items()):
            if bytes(raw) == self.original[pa]: continue
            for offset in range(0, PAGE, 8):
                old = self.original[pa][offset:offset+8]; new = bytes(raw[offset:offset+8])
                if old == new: continue
                if any(old): raise ValueError('Attempted overwrite of native entry')
                result.append(dict(pa=pa+offset, before_hex=old.hex(), after_hex=new.hex()))
        return result
