# SPDX-License-Identifier: MIT
"""A read-mostly exFAT disk composed over host files, without copying the large ones.

compose() writes three small files into a folder:

  usb.vmdk   descriptor: which sectors come from which file
  usb.meta   partition table, exFAT structures and directories
  usb.small  small files, and the padding after the large ones

A file of DIRECT bytes or more (the MAX_DIRECT largest, if there are more) stays where
it is: QEMU reads its sectors from the original. Attach the disk with snapshot=on (drive()): the originals are then opened
read-only and the guest's writes go to a temporary file. The originals must not
change while the emulator runs.

Every file is contiguous and marked NoFatChain. Format reference: Microsoft's
published exFAT specification, revision 1.00.
"""
import datetime
import os
import struct
from pathlib import Path

SECTOR = 512
CLUSTER = 32 << 10
SPC = CLUSTER // SECTOR
PART = 2048                     # first sector of the partition, 1 MiB
FAT_AT = 2048                   # first sector of the FAT in the partition
DIRECT = 1 << 20
SPARE = 16 << 20                # free space offered to the guest
LIMIT = 200 * 10 ** 9           # AutoMounter treats 250 GB and more as extended storage
MAX_DIRECT = 400                # QEMU opens each one; 1000 took over 25 s
COPY_LIMIT = 4 << 30            # usb.small
DESCRIPTOR_LIMIT = (1 << 20) - 1    # QEMU reads no more of a descriptor
PATH_LIMIT = 511                # and no more of a file name in it
END = 0xFFFFFFFF


class ExfatError(ValueError):
    pass


def _round(n, unit):
    return (n + unit - 1) // unit * unit


def upcase_table():
    """The UTF-16 upper case mapping; one unit to one unit, as exFAT needs."""
    table = []
    for i in range(0x10000):
        up = chr(i).upper() if not 0xD800 <= i < 0xE000 else ''
        table.append(ord(up) if len(up) == 1 and ord(up) < 0x10000 else i)
    return table


UPCASE = upcase_table()


def compress(table):
    """The table on disk: FFFF, N stands for N units that map to themselves.

    Only runs over 128 are shortened, so the first 128 units stay literal: the 13.20
    kernel refuses the volume (EINVAL) when the table starts with a shortened run.
    """
    out, i = [], 0
    while i < len(table):
        j = i
        while j < len(table) and table[j] == j:
            j += 1
        if j - i > 128:
            out += [0xFFFF, j - i]
            i = j
        else:
            out.append(table[i])
            i += 1
    return struct.pack(f'<{len(out)}H', *out)


def checksum32(data, value=0, skip=()):
    for i, byte in enumerate(data):
        if i not in skip:
            value = ((value >> 1 | value << 31) + byte) & 0xFFFFFFFF
    return value


def checksum16(data, skip=()):
    value = 0
    for i, byte in enumerate(data):
        if i not in skip:
            value = ((value >> 1 | value << 15) + byte) & 0xFFFF
    return value


def units(name):
    raw = name.encode('utf-16-le')
    return struct.unpack(f'<{len(raw) // 2}H', raw)


def upper(name):
    return tuple(UPCASE[u] for u in units(name))


def entry_set(name, first, size, directory, mtime):
    """The directory entries of one file: file, stream and name entries."""
    chars = units(name)
    if not 1 <= len(chars) <= 255 or any(c < 32 or chr(c) in '"*/:<>?\\|' for c in chars):
        raise ExfatError(f'{name!r} is not a valid exFAT name')
    t = datetime.datetime.fromtimestamp(max(mtime, 315619200), datetime.timezone.utc)
    stamp = (min(t.year, 2107) - 1980) << 25 | t.month << 21 | t.day << 16 | t.hour << 11 | t.minute << 5 | t.second // 2
    names = [chars[i:i + 15] for i in range(0, len(chars), 15)]
    out = bytearray(struct.pack('<BBHHHIIIBBBBB7x', 0x85, 1 + len(names), 0, 0x10 if directory else 0x20, 0,
                                stamp, stamp, stamp, 0, 0, 0x80, 0x80, 0x80))
    name_hash = checksum16(struct.pack(f'<{len(chars)}H', *upper(name)))
    # Flags: 1 = allocation possible, 2 = NoFatChain. An empty file has neither cluster nor chain.
    out += struct.pack('<BBBBHHQIIQ', 0xC0, 3 if size else 1, 0, len(chars), name_hash, 0,
                       size, 0, first if size else 0, size)
    for part in names:
        out += struct.pack('<BB15H', 0xC1, 0, *part, *[0] * (15 - len(part)))
    struct.pack_into('<H', out, 2, checksum16(out, skip=(2, 3)))
    return bytes(out)


class _Dir:
    def __init__(self):
        self.dirs, self.files, self.seen = {}, {}, {}

    def claim(self, name, path):
        old = self.seen.setdefault(upper(name), name)
        if old != name:
            raise ExfatError(f'{path}: exFAT ignores case, and {old!r} is already there')

    def length(self, root=False):
        n = 3 * 32 if root else 0
        for name in [*self.dirs, *self.files]:
            n += 32 * (2 + (len(units(name)) + 14) // 15)
        return max(_round(n, CLUSTER), CLUSTER)


def _tree(files):
    root = _Dir()
    for path in sorted(files):
        *parents, name = path.split('/')
        at = root
        for part in parents:
            if part in at.files:
                raise ExfatError(f'{path}: {part!r} is both a file and a folder')
            at.claim(part, path)
            at = at.dirs.setdefault(part, _Dir())
        if name in at.dirs:
            raise ExfatError(f'{path} is both a file and a folder')
        at.claim(name, path)
        at.files[name] = files[path]
    return root


def _host_name(path):
    """PATH as the bytes QEMU needs in the descriptor, or None if it cannot open it so."""
    text = str(Path(path).resolve())
    try:
        raw = text.encode('mbcs' if os.name == 'nt' else 'utf-8', 'strict')
    except UnicodeEncodeError:
        return None
    return raw if len(raw) <= PATH_LIMIT and not set(raw) & set(b'"\r\n') else None


def _boot(sectors, fat_sectors, heap, clusters, root, serial, used):
    b = bytearray(12 * SECTOR)
    b[:11] = b'\xEB\x76\x90EXFAT   '
    struct.pack_into('<QQIIIIIIHHBBBBB', b, 64, PART, sectors, FAT_AT, fat_sectors, heap, clusters, root,
                     serial, 0x100, 0, 9, SPC.bit_length() - 1, 1, 0x80, used * 100 // clusters)
    b[120:510] = b'\xF4' * 390
    b[510:512] = b'\x55\xAA'
    for i in range(1, 9):                       # extended boot sectors
        b[i * SECTOR + 508:i * SECTOR + 512] = b'\0\0\x55\xAA'
    total = checksum32(b[:11 * SECTOR], skip=(106, 107, 112))
    b[11 * SECTOR:] = struct.pack('<I', total) * (SECTOR // 4)
    return bytes(b)


def _sparse(f, path):
    """Let holes in a new file on Windows take no room."""
    if os.name == 'nt':
        import subprocess
        subprocess.run(['fsutil', 'sparse', 'setflag', str(path)], capture_output=True, timeout=20)


def compose(files, out, label='PROSPERO', direct=DIRECT, spare=SPARE):
    """Write the disk for FILES, {'folder/name': host path}, into OUT; returns the descriptor's path."""
    out = Path(out).resolve()
    root = _tree(files)
    upcase = compress(UPCASE)

    # Sizes first: everything is read once here and must not change afterwards.
    stats = {}
    for path, host in files.items():
        st = os.stat(host)
        stats[path] = (st.st_size, st.st_mtime)
    sizes = sorted((s for s, _ in stats.values()), reverse=True)
    if len(sizes) > MAX_DIRECT:
        direct = max(direct, sizes[MAX_DIRECT] + 1)
    copied = sum(s for s in sizes if s < direct)
    if copied > COPY_LIMIT:
        raise ExfatError(f'{copied / 1e9:.1f} GB in small files would have to be copied; '
                         'pack them into fewer, larger files')
    dirs = []                                   # [(path, _Dir)], parents first

    def walk(path, d):
        dirs.append((path, d))
        for name, sub in d.dirs.items():
            walk(f'{path}{name}/', sub)
    walk('', root)

    count = lambda n: _round(n, CLUSTER) // CLUSTER
    need = (count(len(upcase)) + sum(count(d.length(not p)) for p, d in dirs)
            + sum(count(s) for s, _ in stats.values()) + count(spare))
    bitmap_clusters = 1
    while count((need + bitmap_clusters + 7) // 8) > bitmap_clusters:
        bitmap_clusters += 1
    clusters = need + bitmap_clusters
    fat_sectors = _round((clusters + 2) * 4, SECTOR) // SECTOR
    heap = _round(PART + FAT_AT + fat_sectors, SPC) - PART      # aligned on the disk as well
    sectors = heap + clusters * SPC
    if (PART + sectors) * SECTOR > LIMIT:
        raise ExfatError(f'the disk would have {(PART + sectors) * SECTOR / 1e9:.1f} GB; '
                         f'the limit is {LIMIT / 1e9:.0f} GB')

    # Clusters: structures and directories, small files, then the large ones.
    at = 2
    place = {}

    def take(key, size):
        nonlocal at
        place[key] = at
        at += count(size)
    take(('bitmap',), (clusters + 7) // 8)
    take(('upcase',), len(upcase))
    for path, d in dirs:
        take(('dir', path), d.length(not path))
    meta_end = at
    large = {p for p, (size, _) in stats.items() if size >= direct and _host_name(files[p])}
    for path in sorted(stats, key=lambda p: (p in large, p)):
        if path not in large and stats[path][0] >= direct:
            raise ExfatError(f'{files[path]}: QEMU cannot open this path without a copy; '
                             'use a shorter one with characters of the Windows code page')
        take(('file', path), stats[path][0])
    used = at - 2

    # Metadata, from sector 0 of the disk to the end of the directories.
    meta = bytearray((PART + heap + (meta_end - 2) * SPC) * SECTOR)

    def put(cluster, data):
        o = (PART + heap + (cluster - 2) * SPC) * SECTOR
        meta[o:o + len(data)] = data
    fat = [0xFFFFFFF8, END] + [0] * clusters
    for key in (('bitmap',), ('upcase',), ('dir', '')):
        n = {'bitmap': count((clusters + 7) // 8), 'upcase': count(len(upcase)), 'dir': count(root.length(True))}[key[0]]
        for i in range(place[key], place[key] + n):
            fat[i] = i + 1 if i + 1 < place[key] + n else END
    o = (PART + FAT_AT) * SECTOR
    meta[o:o + len(fat) * 4] = struct.pack(f'<{len(fat)}I', *fat)
    bits = bytearray((clusters + 7) // 8)
    bits[:used // 8] = b'\xFF' * (used // 8)
    if used % 8:
        bits[used // 8] = (1 << used % 8) - 1
    put(place['bitmap',], bits)
    put(place['upcase',], upcase)
    now = max([m for _, m in stats.values()], default=315619200)
    for path, d in dirs:
        data = b''
        if not path:
            name = units(label)
            if len(name) > 11:
                raise ExfatError('the label has more than 11 characters')
            data += struct.pack('<BB11H8x', 0x83, len(name), *name, *[0] * (11 - len(name)))
            data += struct.pack('<BB18xIQ', 0x81, 0, place['bitmap',], len(bits))
            data += struct.pack('<B3xI12xIQ', 0x82, checksum32(upcase), place['upcase',], len(upcase))
        for name, sub in d.dirs.items():
            data += entry_set(name, place['dir', f'{path}{name}/'], sub.length(), True, now)
        for name in d.files:
            size, mtime = stats[path + name]
            data += entry_set(name, place['file', path + name], size, False, mtime)
        put(place['dir', path], data)
    serial = checksum32(repr(sorted(stats.items())).encode())
    boot = _boot(sectors, fat_sectors, heap, clusters, place['dir', ''], serial, used)
    meta[PART * SECTOR:(PART + 24) * SECTOR] = boot * 2
    meta[440:444] = struct.pack('<I', serial)
    meta[446:462] = struct.pack('<B3sB3sII', 0, b'\xFE\xFF\xFF', 7, b'\xFE\xFF\xFF', PART, sectors)
    meta[510:512] = b'\x55\xAA'
    (out / 'usb.meta').write_bytes(meta)

    # Extents. Those in usb.small that follow each other become one.
    extents = [[len(meta) // SECTOR, b'usb.meta', 0]]

    def small(n):
        if extents[-1][1] == b'usb.small':
            extents[-1][0] += n // SECTOR
        elif n:
            extents.append([n // SECTOR, b'usb.small', f.tell() // SECTOR])
    with (out / 'usb.small').open('wb') as f:
        _sparse(f, out / 'usb.small')
        for path in sorted(stats, key=lambda p: (p in large, p)):
            size = stats[path][0]
            whole = size // SECTOR * SECTOR if path in large else 0
            if whole:
                extents.append([whole // SECTOR, _host_name(files[path]), 0])
            rest = _round(size, CLUSTER) - whole
            small(rest)
            with open(files[path], 'rb') as src:
                src.seek(whole)
                data = src.read(rest + 1)
            if len(data) != size - whole:
                raise ExfatError(f'{files[path]} changed while the disk was made')
            f.write(data)
            f.seek(rest - len(data), 1)
        small(_round(spare, CLUSTER))
        f.truncate(f.tell() + _round(spare, CLUSTER))
    total = sum(e[0] for e in extents)
    if total != PART + sectors:
        raise AssertionError((total, PART + sectors))
    text = (b'# Disk DescriptorFile\nversion=1\nCID=fffffffe\nparentCID=ffffffff\n'
            b'createType="twoGbMaxExtentFlat"\n# Extents; no blank line here: QEMU would count the next one twice\n'
            + b''.join(b'RW %d FLAT "%s" %d\n' % tuple(e) for e in extents)
            + b'ddb.adapterType = "ide"\nddb.geometry.cylinders = "%d"\nddb.geometry.heads = "16"\n'
              b'ddb.geometry.sectors = "63"\n' % min(total // 1008, 16383))
    if len(text) > DESCRIPTOR_LIMIT:
        raise ExfatError(f'{len(large)} large files are too many for one disk; pack them into fewer files')
    (out / 'usb.vmdk').write_bytes(text)
    return out / 'usb.vmdk'


def drive(vmdk):
    """QEMU's -drive value for a composed disk; commas in the path are doubled."""
    return f'if=none,id=salina-usb2,format=vmdk,snapshot=on,file={str(vmdk).replace(",", ",,")}'
