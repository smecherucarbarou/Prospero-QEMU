# SPDX-License-Identifier: MIT
"""Read-only graphics evidence for the Prospero GCVM system-RAM model.

The caller supplies a RAM-only reader for the running machine or saved pages.
Register-state offsets are byte addresses. Never interpret VMID as a PID.
"""
import struct

from prospero.gpu_translation import TABLE_ADDRESS, PHYSICAL_ADDRESS, lookup_gbase


def gcvm_context(registers, vmid):
    if not 0 <= vmid < 16:
        raise ValueError('invalid VMID')

    def pair(base):
        i = 4 * (base + 2 * vmid)
        return registers.get(i, 0) | registers.get(i + 4, 0) << 32

    control = registers.get(4 * (0x2880 + vmid), 0)
    root = pair(0x28eb)
    first, last = pair(0x290b), pair(0x292b)
    if (control & 127 != 7 or not root & 1 or not root & TABLE_ADDRESS or
            root & ~(TABLE_ADDRESS | 5) or first > last or last >= 1 << 36):
        raise ValueError(f'no supported GCVM context for VMID {vmid}')
    return root & TABLE_ADDRESS, first, last


def gcvm_extents(read_ram, context, va, length):
    """Translate a bounded read without fetching its payload.

    This models cp_translate and cp_phys_ram_rw, not SDMA/PCI or DCN routing.
    Each invocation starts with a fresh table cache.
    """
    root, first, last = context
    if not (0 < length <= 32 << 20 and first <= va >> 12 and
            (va + length - 1) >> 12 <= last):
        raise ValueError('read outside bounded GCVM range')
    pages = {}

    def table(at, size):
        nonlocal parent
        # lookup_gbase requests one entry at a time, root to leaf. Reject
        # unsupported directories before reading through them, as CP does.
        if parent & (10 | 1 << 51 | 1 << 54):
            raise ValueError('unsupported table domain')
        start = at & -4096
        if start not in pages:
            pages[start] = read_ram(start, 4096)
        raw = pages[start][at - start:at - start + size]
        parent = int.from_bytes(raw, 'little')
        return raw

    extents = []
    while length:
        parent = 0
        entry = lookup_gbase(table, root, va)
        if entry.error or not entry.system:
            raise ValueError(entry.error or 'unsupported local leaf')
        size = entry.page_size
        allowed = PHYSICAL_ADDRESS | 0xfff | (7 << 48)
        if size == 1 << 21:
            allowed |= 1 << 54
        if entry.pte & ~allowed:
            raise ValueError('unsupported PTE flags')
        chunk = min(length, size - va % size)
        if extents and sum(extents[-1]) == entry.physical:
            extents[-1][1] += chunk
        else:
            extents.append([entry.physical, chunk])
        va += chunk
        length -= chunk
    return extents


def read_gcvm(read_ram, context, va, length):
    """Return exact bytes and observed physical extents. Live reads are non-atomic."""
    extents = gcvm_extents(read_ram, context, va, length)
    blocks = []
    for pa, count in extents:
        block = read_ram(pa, count)
        if len(block) != count:
            raise ValueError('incomplete captured RAM')
        # Preserve a snapshot of mutable reader buffers. A contiguous
        # pmemsave already returned immutable bytes, often an entire 4K plane.
        blocks.append(bytes(block))
    return (blocks[0] if len(blocks) == 1 else b''.join(blocks)), extents


def untile_sw27(data, width, height, pitch, *, pbx=0):
    """Unpack the modeled 32-bit swizzle 27 layout, retaining memory channels.

    Requires whole 64 KiB tiles at the aligned base. Does not resolve DCC,
    mip chains or MSAA. This checks emulator consistency, not hardware layout.
    """
    if not (0 < width <= pitch <= 8192 and 0 < height <= 8192 and 0 <= pbx < 256):
        raise ValueError('invalid swizzle 27 extent or pipe/bank XOR')
    columns = (pitch + 127) // 128
    if len(data) != columns * ((height + 127) // 128) * 65536:
        raise ValueError('expected complete tile rows')

    # GFX10 16-pipe 64K_R_X, 4 bytes, 1 sample. Bit selectors in
    # increasing dword address order, independent of the C implementation.
    rows = []
    for y in range(128):
        row = []
        for x in range(128):
            bits = (x, x >> 1, y, y >> 1, y >> 2, x >> 2,
                    (x ^ y) >> 3, (x ^ y) >> 4,
                    (x >> 6) ^ (y >> 5), (x >> 5) ^ (y >> 6),
                    y >> 3, x >> 4, y >> 6, x >> 6)
            index = sum((bit & 1) << pos for pos, bit in enumerate(bits))
            row.append(index ^ ((pbx & 0xcf) << 6))
        rows.append(row)
    src = memoryview(data).cast('I')
    out = bytearray(width * height * 4)
    dst = memoryview(out).cast('I')
    for y in range(height):
        row = rows[y % 128]
        for x in range(0, width, 128):
            base = (y // 128 * columns + x // 128) * 16384
            start = y * width + x
            for dx in range(min(128, width - x)):
                dst[start + dx] = src[base + row[dx]]
    return bytes(out)


def packets(data):
    """Walk one captured PM4 extent without guessing past a truncated packet."""
    if len(data) % 4:
        raise ValueError('unaligned PM4 capture')
    pos = 0
    while pos < len(data) // 4:
        header, = struct.unpack_from('<I', data, pos * 4)
        kind = header >> 30
        if kind == 2:
            op, length = None, 1
        elif kind == 3:
            op = header >> 8 & 255
            length = ((header >> 16) & 0x3fff) + 2
            if op == 0x10 and length == 0x4001:
                length = 1
        else:
            raise ValueError(f'unsupported PM4 header {header:#x} at DW {pos}')
        if pos + length > len(data) // 4:
            raise ValueError(f'incomplete packet at DW {pos}')
        yield pos, op, struct.unpack_from(f'<{length}I', data, pos * 4)
        pos += length


def describe(data):
    """Extract explicit writes and candidates. No inference of retirement."""
    events = []
    for pos, op, w in packets(data):
        event = dict(pos=pos, op=op, predicated=bool(w[0] & 1))
        if op in (0x3f, 0x33) and len(w) == 4:
            event.update(ib=(w[1] & ~3) | ((w[2] & 0xffff) << 32),
                         dwords=w[3] & 0xfffff, control=w[3])
        elif op in (0x3f, 0x33) and len(w) == 14:
            event.update(mode=w[1] & 3, function=(w[1] >> 8) & 7,
                         arms=[dict(ib=(w[i] & ~3) | ((w[i + 1] & 0xffff) << 32),
                                    dwords=w[i + 2] & 0xfffff) for i in (8, 11)])
        elif op in (0x15, 0x16):
            event.update(dispatch=w[1:])
        elif op in (0x49, 0x47) and len(w) >= (7 if op == 0x49 else 6):
            if op == 0x49:
                control, lo, hi, a, b = w[2:7]
            else:
                lo, control, a, b = w[2:6]
                hi = control & 0xffff
            select = control >> 29
            if select not in (1, 2):
                continue
            event.update(fence=(lo & ~3) | hi << 32, size=select * 4,
                         expected=a if select == 1 else a | b << 32)
        elif op in (0x69, 0x6a) and len(w) >= 3:
            start = 0xa000 + (w[1] & 0xffff)
            regs = {hex(i): v for i, v in enumerate(w[2:], start)
                    if 0xa318 <= i <= 0xa326 or i in (0xa390, 0xa3b0, 0xa3b8)}
            if not regs:
                continue
            event.update(cb0=regs)
        elif op in (0x2d, 0x35, 0x27, 0x24, 0x25, 0x2c, 0x38):
            event.update(draw=w[1:])
        else:
            continue
        events.append(event)
    return events
