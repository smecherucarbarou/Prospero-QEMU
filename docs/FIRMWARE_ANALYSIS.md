# Local PS5 firmware analysis — 12 November 2026

## Identification

The automatically discovered input is `firmware\PS5UPDATE.PUP`.
It was opened only for reading. The analyzer computed the complete SHA-256
before and after parsing/scanning and checked unchanged length and modification
time. No firmware bytes were executed, patched, decrypted or redistributed.

| Property | Verified result |
| --- | --- |
| Length | **1,247,471,104 bytes** |
| SHA-256 | `767a94eac034d33907a6ff57af05bc30ce057258ad1cf4b5ffb75d5e21112561` |
| Package | **Update**, not Recovery |
| Short release identity | **13.60.00** |
| Archived Sony `upd_version` | `13.60.00.00` |
| Full release label | `26.05-13.60.00.07-00.00.00.0.1` |
| Archived SDK version | `13.60.00.07-00.00.00.0.1` |
| Image build-date path | `2026_0717` |

Identity is established by matching **both** measured SHA-256 and length to the
`system_pup/image` in an
[archived Sony updatelist](https://github.com/MewX/ps5-official-firmware-list/blob/6f4bc337885d51280529b729fed69ae11754066a/updatelists/updatelist.2026_0717.13.60.00.xml).
Its image URL contains `sys_<matching-sha256>`; the associated `system_pup`
contains the version/label above. We did not mistake the separate `force_update`
version for the image version. The XML snapshot's SHA-256 is
`6fff59d140b1bf193803bbf12a48916b1b7d719933fb5af865aecfcd4de9f5ab`.

This is an exact checksum identity against archived metadata, not a version
field read from decrypted firmware. The metadata archive is community-hosted;
Sony signature authentication has **not** been performed. Sony's
[current support page](https://www.playstation.com/en-us/support/hardware/ps5/system-software/)
offers separate update and reinstallation files with the same filename, so the
filename alone cannot identify package type. No additional PUP was downloaded.

## Actual container structure

The observed layout agrees with the original parser declarations in
[`include/bls.h`](https://github.com/zecoxao/ps5-pup-decrypt/blob/290f5dd216b6878223457f51b32127acc480964a/include/bls.h).
Little-endian fields were checked against the input bytes and file bounds.

| Offset | Field | Observed value |
| --- | --- | --- |
| `0x00` | Magic | `SLB2` / `0x32424c53` |
| `0x04` | Container version | 3 |
| `0x08` | Raw flags | `0x00010000`; meaning not inferred |
| `0x0c` | File count | 1 |
| `0x10` | Block count | 2,436,467 blocks of 512 bytes |
| `0x14..0x1f` | Reserved/unknown | Zero in this file |
| `0x20` | Entry table | One `0x30`-byte record |

The block count times 512 equals the full file size exactly. The entry table
starts at **0x20**, not at 0x30. Each entry contains a 32-bit block offset, a
32-bit size, eight reserved bytes and a 32-byte terminated name. The parser
rejects excessive counts, out-of-bounds/overlapping ranges, unknown versions
and unsafe names. It does not allocate buffers based on opaque encrypted counts.

| Accessible entry | Offset | Size | SHA-256 |
| --- | --- | --- | --- |
| `PS5UPDATE1.PUP` | `0x400` (block 2) | 1,247,469,973 bytes | `d99be92fe5ac516548b0f3d98bebf7c19392b1fb8cbb252a97d8bb78828c4228` |

There are 107 bytes between the end of this entry and the full container end.
The entry is accessible as a raw byte range; that does not make its protected
components readable. No duplicate 1.24 GB extracted file was needed for analysis.

## Nested PUP prefix and protected metadata

The nested entry begins with these 16 readable bytes:

```text
54 14 f5 ee 10 01 01 32 04 00 00 00 b0 05 e0 0d
```

| Relative offset | Result |
| --- | --- |
| `0x00` | PUP magic `0xeef51454` |
| `0x04` | Unknown format field `0x32010110`; **not** interpreted as firmware version |
| `0x08` | Unknown field 4 |
| `0x0a` | Raw flags 0 |
| `0x0b` | Unknown byte 0 |
| `0x0c` | Header part 1,456 bytes |
| `0x0e` | Hash/signature part 3,552 bytes |
| Combined span | 5,008 bytes (`0x1390`) |

The source
[`decrypt_pup_data`](https://github.com/zecoxao/ps5-pup-decrypt/blob/290f5dd216b6878223457f51b32127acc480964a/source/decrypt.c)
passes this combined header to a console operation before reading file size,
segment count or segment descriptors. The implementation uses
[`/dev/pup_update0` and decrypt-header ioctl `0xc0184402`](https://github.com/zecoxao/ps5-pup-decrypt/blob/290f5dd216b6878223457f51b32127acc480964a/source/encryptsrv.c).
Those facilities have not been implemented or invoked on this PC.

Consequently bytes after the first 16 were treated as protected/opaque, not as
plaintext descriptor fields. They do not yield a verified list of kernel,
Titania, bootloader, filesystem or version-XML segments here. Compression flags,
segment IDs, sizes and individual encryption states remain **unknown**. Known
component names in public unpacker code are a research guide, not components
successfully recovered from this file.

Three 64 KiB samples in the opaque region have entropy 7.997225, 7.996901 and
7.997276 bits/byte. These values are consistent with protected or compressed
data. Entropy alone does **not** prove encryption; the protected-header finding
comes from the prefix and the on-console source sequence.

## Signature scan and usable boot material

The analyzer scanned all **1,247,471,104 bytes** using bounded streaming buffers.
It found one SLB2 magic at zero and one PUP magic at `0x400`; no ELF, SCE, ZIP
local-header or Zstandard frame magic was found. The scanner labels signatures
as candidates, since random protected bytes could otherwise create false hits.
No speculative decompression or encrypted segment interpretation was attempted.

**No usable kernel or executable boot component was recovered.** This is a
bounded negative finding for the accessible structures and scan, not proof
that the update contains no encrypted kernel. The PUP must not be supplied
directly to `-kernel` or the reference trampoline's `-initrd`.

The
[pinned reference](https://github.com/R0nov4/ps5-kernel-qemu/tree/429fe62d1f611f09a925354ab17f5ef65e1786bd)
targets the same 13.60 release, but expects a **65,224,704-byte live kernel dump**
with reconstruction/patch assumptions, not a retail update archive. Release
identity does not establish binary equivalence or the required loader state.
We did not download its separate proprietary kernel dump or run its download
and patch scripts. Boot remains blocked on an authorized usable kernel image
and a verified loader/memory contract.

## Reproduction and evidence

```powershell
.\scripts\bootstrap.ps1
python scripts/analyze-firmware.py
```

The default discovery is case-insensitive for `.pup` and does not depend on
the exact filename. Output is
`evidence/iteration-002/firmware-analysis.json` (`evidence/iteration-002/firmware-analysis.json`, excluded local research artifact).
The original archive is excluded from Git. Research checkouts are pinned in
`tools.lock.json`; no research decryptor is compiled or executed. Firmware parser
tests use small synthetic containers, including malformed/truncated cases.
