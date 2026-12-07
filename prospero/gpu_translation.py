# SPDX-License-Identifier: MIT
"""Read-only reconstruction of original 7.00 gbase page-table lookups.

This is an evidence decoder, not a DMA provider. In particular, finding a GPU
PTE does not authorize bypassing the separate PCI/IOMMU address space. The
layout follows unchanged kernel 80ba85f0..80ba8721 and 80ba911c..80ba9158.
Readable/writeable, SYSTEM and TMZ bits agree with public AMD GPUVM definitions.
No tables, mappings, credentials or guest state are created here.
"""
from dataclasses import dataclass, field
from typing import Callable

TABLE_ADDRESS = 0x0000ffffffffffc0
PHYSICAL_ADDRESS = 0x000000fffffff000


class TranslationError(ValueError):
    pass


@dataclass
class Lookup:
    address: int
    steps: list = field(default_factory=list)
    physical: int | None = None
    page_size: int | None = None
    pte: int | None = None
    system: bool = False
    error: str | None = None


def lookup_gbase(read: Callable[[int, int], bytes], root: int, address: int,
                 *, write: bool = False) -> Lookup:
    """Decode the observed four-level native layout using captured physical RAM.

    The 7.00 software walker has 2 MiB leaves, BFS=1 (8 KiB), BFS=4
    (64 KiB), and optional TF from a 64 KiB entry to eight 8 KiB entries.
    Missing capture data and unsupported layouts stay failures. Root selection
    and the DCN request's upstream address domain are outside this function.
    """
    result = Lookup(address)

    def entry(at, kind):
        raw = read(at, 8)
        if len(raw) != 8:
            raise TranslationError('incomplete captured entry')
        value = int.from_bytes(raw, 'little')
        result.steps.append({'kind': kind, 'address': hex(at), 'entry': hex(value)})
        if not value & 1:
            raise TranslationError('entry not valid')
        return value

    try:
        if not root or root & 63 or not 0 <= address < 1 << 48:
            raise TranslationError('invalid root or GPU virtual address')
        table = root
        for shift in (39, 30):
            pde = entry(table + ((address >> shift) & 511) * 8, f'PD{(shift-21)//9}')
            if pde & (1 << 54):
                raise TranslationError('unsupported upper-level leaf')
            table = pde & TABLE_ADDRESS
        pde = entry(table + ((address >> 21) & 511) * 8, 'PD0')
        if pde & (1 << 54):
            pte, size = pde, 1 << 21
        else:
            bfs = pde >> 59
            table = pde & TABLE_ADDRESS
            if bfs == 1:
                pte, size = entry(table + ((address & 0x1fffff) >> 13) * 8, '8K PTE'), 8192
            elif bfs == 4:
                pte, size = entry(table + ((address & 0x1fffff) >> 16) * 8, '64K PTE'), 65536
                if pte & (1 << 56):
                    pte = entry((pte & TABLE_ADDRESS) + ((address >> 13) & 7) * 8, 'TF 8K PTE')
                    size = 8192
            else:
                raise TranslationError(f'unsupported native PDE BFS {bfs}')
        result.pte, result.page_size = pte, size
        result.system = bool(pte & 2)
        if pte & (1 << 3):
            raise TranslationError('protected TMZ page')
        if pte & (1 << 51):
            raise TranslationError('PRT page')
        if not pte & (64 if write else 32):
            raise TranslationError('requested GPU permission absent')
        result.physical = (pte & PHYSICAL_ADDRESS & -size) | (address & (size - 1))
    except (TranslationError, KeyError) as error:
        result.error = str(error)
    return result


def lookup_pci_model(read: Callable[[int, int], bytes], root: int, address: int) -> dict:
    """Replay the current HV PCI walker, separately from the native GPU lookup.

    This describes the model, including its still unverified leaf-permission
    interpretation. It does not assert that this is the correct DCN request
    domain. An absent binding is reported instead of predicting pass-through.
    """
    steps = []
    try:
        if not root or root & 4095 or not 0 <= address < 1 << 48:
            raise TranslationError('invalid or absent captured PCI root')
        table = root
        for level, shift in enumerate((39, 30, 21, 12)):
            at = table + ((address >> shift) & 511) * 8
            raw = read(at, 8)
            if len(raw) != 8:
                raise TranslationError('incomplete captured PCI entry')
            value = int.from_bytes(raw, 'little')
            steps.append({'level': level, 'address': hex(at), 'entry': hex(value)})
            table = value & 0x000ffffffffff000
            if level < 3 and value & 1 and not value & 128:
                continue
            if level == 0 or not (value & (1 << 52) or value & 1):
                raise TranslationError('PCI model read fault')
            mask = (1 << shift) - 1
            return {'steps': steps, 'physical': hex((table & ~mask) | (address & mask)),
                    'error': None}
        raise TranslationError('no PCI model leaf')
    except (TranslationError, KeyError) as error:
        return {'steps': steps, 'physical': None, 'error': str(error)}
