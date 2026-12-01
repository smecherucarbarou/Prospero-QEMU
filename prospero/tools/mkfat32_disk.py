#!/usr/bin/env python3
"""Build a standalone GPT + FAT32 (with VFAT LFN) raw disk image.

No external tools or mount privileges required.  Produces a spec-compliant
protective MBR + primary/backup GPT (partition 1 at LBA 2048) containing a
FAT32 filesystem populated from a host directory tree (or individual files).

Usage:
    mkfat32_disk.py OUT.img --size-mib 256 --root-dir STAGING_DIR
    mkfat32_disk.py OUT.img --size-mib 64 --raw-fat32  # unpartitioned FAT32
"""
import argparse
import os
import struct
import uuid
import zlib
from pathlib import Path

SEC = 512
PART_START_LBA = 2048
BASIC_DATA_GUID = uuid.UUID('EBD0A0A2-B9E5-4433-87C0-68B6B72699C7').bytes_le


def lfn_checksum(short11: bytes) -> int:
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_short_name(name: str, used: set) -> bytes:
    base, dot, ext = name.partition('.')
    if '.' in name:
        idx = name.rfind('.')
        base, ext = name[:idx], name[idx + 1:]
    else:
        base, ext = name, ''
    clean = lambda s: ''.join(c for c in s.upper() if c.isalnum() or c in '_-$~')
    cb = clean(base) or 'FILE'
    ce = clean(ext)[:3]
    cand = (cb[:8].ljust(8) + ce.ljust(3)).encode('ascii')
    if cand not in used and len(cb) <= 8 and len(ce) <= 3 and name.upper() == (cb + ('.' + ce if ce else '')):
        used.add(cand)
        return cand
    for n in range(1, 999999):
        suf = f'~{n}'
        b8 = (cb[:8 - len(suf)] + suf).ljust(8)
        cand = (b8 + ce.ljust(3)).encode('ascii')
        if cand not in used:
            used.add(cand)
            return cand
    raise RuntimeError('Too many short name collisions')


def lfn_entries(long_name: str, short11: bytes) -> bytes:
    chk = lfn_checksum(short11)
    u16 = [ord(c) for c in long_name] + [0]
    while len(u16) % 13 != 0:
        u16.append(0xFFFF)
    chunks = [u16[i:i + 13] for i in range(0, len(u16), 13)]
    out = bytearray()
    for rev_i in range(len(chunks) - 1, -1, -1):
        seq = (rev_i + 1) | (0x40 if rev_i == len(chunks) - 1 else 0)
        ch = chunks[rev_i]
        ent = bytearray(32)
        ent[0] = seq
        for j in range(5):
            struct.pack_into('<H', ent, 1 + j * 2, ch[j])
        ent[11] = 0x0F
        ent[12] = 0
        ent[13] = chk
        for j in range(6):
            struct.pack_into('<H', ent, 14 + j * 2, ch[5 + j])
        struct.pack_into('<H', ent, 26, 0)
        for j in range(2):
            struct.pack_into('<H', ent, 28 + j * 2, ch[11 + j])
        out += ent
    return bytes(out)


def dirent(short11: bytes, attr: int, cluster: int, size: int) -> bytes:
    ent = bytearray(32)
    ent[0:11] = short11
    ent[11] = attr
    struct.pack_into('<H', ent, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into('<H', ent, 26, cluster & 0xFFFF)
    struct.pack_into('<I', ent, 28, size)
    return bytes(ent)


def build_fat32(part_sectors: int, root_dir: Path, label: str = 'PS5SYSTEM') -> bytearray:
    spc = 8  # 4 KiB clusters
    reserved = 32
    nfats = 2
    # Compute FAT size in sectors
    data_est = part_sectors - reserved
    nclusters_est = data_est // spc
    spf = ((nclusters_est + 2) * 4 + SEC - 1) // SEC
    data_start_sec = reserved + nfats * spc * 0 + nfats * spf
    nclusters = (part_sectors - data_start_sec) // spc
    assert nclusters >= 65525, f'FAT32 requires >= 65525 clusters, got {nclusters} (use >= 260 MiB or smaller spc)'

    img = bytearray(part_sectors * SEC)
    fat = [0] * (nclusters + 2)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF
    next_clus = 2

    def alloc_chain(num_bytes: int) -> list:
        nonlocal next_clus
        cnt = max(1, (num_bytes + spc * SEC - 1) // (spc * SEC))
        if next_clus + cnt > nclusters + 2:
            raise RuntimeError('FAT32 image full')
        chain = list(range(next_clus, next_clus + cnt))
        next_clus += cnt
        for a, b in zip(chain, chain[1:]):
            fat[a] = b
        fat[chain[-1]] = 0x0FFFFFFF
        return chain

    def write_chain(chain: list, data: bytes):
        clus_bytes = spc * SEC
        for idx, c in enumerate(chain):
            off = (data_start_sec + (c - 2) * spc) * SEC
            chunk = data[idx * clus_bytes:(idx + 1) * clus_bytes]
            img[off:off + len(chunk)] = chunk

    def populate_dir(host_dir: Path, parent_clus: int, is_root: bool) -> int:
        entries = bytearray()
        used = set()
        if not is_root:
            # Reserve placeholder for '.' and '..' (filled after cluster alloc)
            entries += bytes(64)
        items = sorted(host_dir.iterdir(), key=lambda p: p.name.lower()) if host_dir.exists() else []
        for item in items:
            short11 = make_short_name(item.name, used)
            entries += lfn_entries(item.name, short11)
            if item.is_dir():
                sub_clus = populate_dir(item, 0, False)
                entries += dirent(short11, 0x10, sub_clus, 0)
            else:
                data = item.read_bytes()
                if len(data) == 0:
                    fclus = 0
                else:
                    ch = alloc_chain(len(data))
                    write_chain(ch, data)
                    fclus = ch[0]
                entries += dirent(short11, 0x20, fclus, len(data))
        entries += bytes(32)  # end-of-directory marker
        chain = alloc_chain(len(entries))
        my_clus = chain[0]
        if not is_root:
            entries[0:32] = dirent(b'.          ', 0x10, my_clus, 0)
            entries[32:64] = dirent(b'..         ', 0x10, parent_clus, 0)
        write_chain(chain, bytes(entries))
        return my_clus

    # Reserve cluster 2 for root directory by populating root last? Better: populate recursively,
    # then fix up '..' if needed (or set root_clus to whatever populate_dir returns!).
    root_clus = populate_dir(root_dir, 0, True)

    # Fix '..' entries in immediate subdirectories of root (standard FAT32 uses 0 for root '..')
    # Already 0!

    # Write FAT1 and FAT2
    fat_bytes = struct.pack(f'<{len(fat)}I', *fat)
    for f in range(nfats):
        off = (reserved + f * spf) * SEC
        img[off:off + len(fat_bytes)] = fat_bytes

    # Boot sector (VBR)
    vbr = bytearray(SEC)
    vbr[0:3] = b'\xEB\x58\x90'
    vbr[3:11] = b'MSDOS5.0'
    struct.pack_into('<HBHBHHBHHHII', vbr, 11,
                     SEC, spc, reserved, nfats, 0, 0, 0xF8, 0, 63, 255, PART_START_LBA, part_sectors)
    struct.pack_into('<IHHIHH', vbr, 36, spf, 0, 0, root_clus, 1, 6)
    vbr[64] = 0x80
    vbr[66] = 0x29
    struct.pack_into('<I', vbr, 67, 0x20261130)
    vbr[71:82] = label[:11].ljust(11).encode('ascii')
    vbr[82:90] = b'FAT32   '
    vbr[510:512] = b'\x55\xAA'
    img[0:SEC] = vbr
    img[6 * SEC:7 * SEC] = vbr  # backup VBR

    # FSInfo sector at sector 1 and backup at sector 7
    fsi = bytearray(SEC)
    struct.pack_into('<I', fsi, 0, 0x41615252)
    struct.pack_into('<I', fsi, 484, 0x61417272)
    struct.pack_into('<II', fsi, 488, nclusters - (next_clus - 2), next_clus)
    struct.pack_into('<I', fsi, 508, 0xAA550000)
    img[SEC:2 * SEC] = fsi
    img[7 * SEC:8 * SEC] = fsi
    return img


def wrap_gpt(part_img: bytearray, part_name: str = 'system') -> bytearray:
    part_sectors = len(part_img) // SEC
    total_sectors = PART_START_LBA + part_sectors + 34  # 33 backup GPT sectors + 1
    disk = bytearray(total_sectors * SEC)

    # Protective MBR at LBA 0
    mbr = bytearray(SEC)
    mbr[446 + 4] = 0xEE
    struct.pack_into('<II', mbr, 446 + 8, 1, min(0xFFFFFFFF, total_sectors - 1))
    mbr[510:512] = b'\x55\xAA'
    disk[0:SEC] = mbr

    # Partition entry array (128 entries * 128 bytes = 32 sectors)
    ents = bytearray(128 * 128)
    first_lba = PART_START_LBA
    last_lba = PART_START_LBA + part_sectors - 1
    part_guid = uuid.UUID('11111111-2222-3333-4444-555555555555').bytes_le
    disk_guid = uuid.UUID('aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee').bytes_le
    ents[0:16] = BASIC_DATA_GUID
    ents[16:32] = part_guid
    struct.pack_into('<QQQ', ents, 32, first_lba, last_lba, 0)
    name_u16 = part_name.encode('utf-16le')[:72]
    ents[56:56 + len(name_u16)] = name_u16
    ents_crc = zlib.crc32(ents) & 0xFFFFFFFF

    def make_hdr(my_lba: int, alt_lba: int, ent_lba: int) -> bytes:
        h = bytearray(92)
        h[0:8] = b'EFI PART'
        struct.pack_into('<IIIIQQQQ', h, 8, 0x00010000, 92, 0, 0, my_lba, alt_lba, 34, total_sectors - 34)
        h[56:72] = disk_guid
        struct.pack_into('<QIII', h, 72, ent_lba, 128, 128, ents_crc)
        crc = zlib.crc32(h) & 0xFFFFFFFF
        struct.pack_into('<I', h, 16, crc)
        return bytes(h)

    disk[1 * SEC:1 * SEC + 92] = make_hdr(1, total_sectors - 1, 2)
    disk[2 * SEC:2 * SEC + len(ents)] = ents
    disk[PART_START_LBA * SEC:(PART_START_LBA + part_sectors) * SEC] = part_img
    backup_ents_lba = total_sectors - 33
    disk[backup_ents_lba * SEC:backup_ents_lba * SEC + len(ents)] = ents
    disk[(total_sectors - 1) * SEC:(total_sectors - 1) * SEC + 92] = make_hdr(total_sectors - 1, 1, backup_ents_lba)
    return disk


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--size-mib', type=int, default=264)
    ap.add_argument('--root-dir', required=True)
    ap.add_argument('--part-name', default='system')
    ap.add_argument('--raw-fat32', action='store_true')
    a = ap.parse_args()
    part_sectors = (a.size_mib * 1024 * 1024) // SEC
    fat = build_fat32(part_sectors, Path(a.root_dir))
    out_img = fat if a.raw_fat32 else wrap_gpt(fat, a.part_name)
    Path(a.out).write_bytes(out_img)
    print(f'wrote {a.out} ({len(out_img) // (1024*1024)} MiB, {"raw FAT32" if a.raw_fat32 else "GPT+FAT32"})')


if __name__ == '__main__':
    main()
