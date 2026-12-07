#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create NEW sparse virtual Titania media; never accepts an existing output.

Host-private metadata, not Sony on-media encoding. Pool sizes are explicit;
geometry is a virtual profile using independently recovered 7.00 arithmetic.
Partitions: --partition NSID:LPID:SUPERBLOCKS (active, disjoint reserved extents).
No input firmware, guest filesystem or kernel is modified.
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import struct
import zlib
import uuid

LPS = 16384 + 1024
SLOT = 4096 + LPS * 32


def sparse(file):
    if os.name == 'nt':
        import msvcrt
        returned = ctypes.c_ulong()
        control = ctypes.windll.kernel32.DeviceIoControl
        control.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p,
                            ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong,
                            ctypes.c_void_p, ctypes.c_void_p]
        if not control(msvcrt.get_osfhandle(file.fileno()), 0x900c4, None, 0,
                       None, 0, ctypes.byref(returned), None):
            raise ctypes.WinError()


def resize_sparse(file, size):
    if os.name == 'nt':
        # CRT ftruncate can zero-fill the whole extension, even on sparse NTFS.
        import msvcrt
        handle = ctypes.c_void_p(msvcrt.get_osfhandle(file.fileno()))
        kernel = ctypes.windll.kernel32
        kernel.SetFilePointerEx.argtypes = [ctypes.c_void_p, ctypes.c_longlong,
                                           ctypes.c_void_p, ctypes.c_ulong]
        kernel.SetEndOfFile.argtypes = [ctypes.c_void_p]
        if not kernel.SetFilePointerEx(handle, size, None, 0) or not kernel.SetEndOfFile(handle):
            raise ctypes.WinError()
    else:
        file.truncate(size)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--ns1-tlc', type=int, required=True)
    ap.add_argument('--ns2-tlc', type=int, required=True)
    ap.add_argument('--ns3-slc', type=int, required=True)
    ap.add_argument('--partition', action='append', default=[])
    args = ap.parse_args()
    counts = [args.ns1_tlc, args.ns2_tlc, args.ns3_slc]
    if any(n <= 0 or n > 65535 for n in counts):
        ap.error('pool superblock counts must be 1..65535')
    geometry = 0x200401c0
    sb = (geometry & 65535) * (geometry >> 24) * 16384
    capacities = [counts[0] * sb * 3, counts[1] * sb * 3, counts[2] * sb]
    body = bytearray(LPS * 32)
    cursors = [0, 0, 0]
    parts = []
    seen = set()
    # Ordered by namespace/id; on-media reader validates disjoint extents.
    try:
        requested = sorted(tuple(map(int, x.split(':'))) for x in args.partition)
        for ns, lp, count in requested:
            if ns not in (2, 3) or not 0 <= lp < (16384 if ns == 2 else 1024) or count <= 0:
                raise ValueError('invalid partition')
            if (ns, lp) in seen:
                raise ValueError('duplicate partition')
            seen.add((ns, lp))
            size = count * sb * (3 if ns == 2 else 1)
            if size > 1 << 40 or size > capacities[ns - 1] - cursors[ns - 1]:
                raise ValueError('partition exceeds pool or address limit')
            index = lp + (16384 if ns == 3 else 0)
            struct.pack_into('<QQI', body, index * 32, cursors[ns - 1], size, 1)
            parts.append(dict(nsid=ns, lpid=lp, offset=cursors[ns - 1], bytes=size,
                              state='active'))
            cursors[ns - 1] += size
    except (ValueError, TypeError) as e:
        ap.error(str(e))
    image = bytearray(SLOT)
    struct.pack_into('<8sIIQIIQQQQII', image, 0, b'PTFTL01\0', 1, SLOT, 0,
                     0, geometry, sum(capacities), *capacities, zlib.crc32(body), 0)
    image[4096:] = body
    media_uuid = uuid.uuid4().bytes
    image[80:96] = media_uuid
    struct.pack_into('<I', image, 68, zlib.crc32(image[:4096]))
    args.out.mkdir(parents=True, exist_ok=False)
    with (args.out / 'data.raw').open('xb') as f:
        sparse(f)
        resize_sparse(f, sum(capacities) + 4096)
        f.seek(0)
        data_header = bytearray(4096)
        data_header[:8] = b'PTDATA01'
        data_header[16:32] = media_uuid
        f.write(data_header)
        f.flush()
        os.fsync(f.fileno())
    with (args.out / 'metadata.raw').open('xb') as f:
        f.write(image)
        f.write(image)
        f.flush()
        os.fsync(f.fileno())
    receipt = dict(format='PTFTL01', geometry=hex(geometry), slc_superblock_bytes=sb,
                   namespace_bytes=capacities, data_virtual_bytes=sum(capacities),
                   data_file_bytes=sum(capacities) + 4096, media_uuid=media_uuid.hex(),
                   partitions=parts, clean=True,
                   metadata_sha256=hashlib.sha256(image * 2).hexdigest(),
                   assumptions=['functional virtual profile, not physical NAND capture',
                                'vendor C0 after validated clean mount is experimental',
                                'unformatted/dirty recovery and safe-open unsupported'])
    (args.out / 'provision.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(receipt, indent=2))


if __name__ == '__main__':
    main()
