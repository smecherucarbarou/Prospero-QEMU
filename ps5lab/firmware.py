"""Read-only, bounded SLB2/PUP inspection. No decryption or execution.

Layout validated against zecoxao/ps5-pup-decrypt include/{bls,pup}.h and
source/decrypt.c. The protected extended header must NOT be parsed as plaintext.
"""
from collections import Counter
import hashlib
import math
from pathlib import Path
import struct
from urllib.parse import urlparse
import xml.etree.ElementTree as ET

BLOCK = 512


class FirmwareFormatError(ValueError):
    pass


def read_at(stream, size, offset, length):
    if offset < 0 or length < 0 or offset > size or length > size - offset:
        raise FirmwareFormatError(f"Out-of-bounds read: offset={offset:#x}, length={length:#x}")
    stream.seek(offset)
    result = stream.read(length)
    if len(result) != length:
        raise FirmwareFormatError("Truncated input while reading")
    return result


def parse_slb2(stream, size):
    header = read_at(stream, size, 0, 32)
    magic, version, flags, count, blocks = struct.unpack_from("<5I", header)
    if magic != 0x32424C53:
        raise FirmwareFormatError("Not an SLB2 container")
    if version not in (1, 3):
        raise FirmwareFormatError("Unsupported SLB2 version")
    if not 1 <= count <= 1024:
        raise FirmwareFormatError("Unreasonable SLB2 entry count")
    if blocks * BLOCK != size:
        raise FirmwareFormatError("SLB2 block count does not match file size")
    table_end = 32 + 48 * count
    table = read_at(stream, size, 32, 48 * count)
    entries = []
    names = set()
    for index in range(count):
        block, length, reserved, raw_name = struct.unpack_from("<II8s32s", table, index * 48)
        if b"\0" not in raw_name:
            raise FirmwareFormatError("SLB2 name is not terminated")
        try:
            name = raw_name.split(b"\0", 1)[0].decode("ascii", errors="strict")
        except UnicodeDecodeError as exc:
            raise FirmwareFormatError("Non-ASCII SLB2 name") from exc
        if not name or name in names or any(c in name for c in "/\\:") or name in (".", ".."):
            raise FirmwareFormatError("Unsafe or duplicate SLB2 name")
        names.add(name)
        offset = block * BLOCK
        if offset < table_end or length <= 0 or offset > size or length > size - offset:
            raise FirmwareFormatError("SLB2 entry overlaps header or exceeds input")
        if any(offset < old["offset"] + old["size"] and old["offset"] < offset + length for old in entries):
            raise FirmwareFormatError("Overlapping SLB2 entries")
        entries.append({"index": index, "name": name, "block_offset": block,
                        "offset": offset, "size": length, "reserved_hex": reserved.hex()})
    return {"magic": "SLB2", "version": version, "flags_raw": flags,
            "entry_count": count, "block_count": blocks, "table_offset": 32,
            "table_entry_size": 48, "reserved_hex": header[20:].hex(), "entries": entries}


def parse_pup_prefix(data, available_size):
    if len(data) < 16:
        raise FirmwareFormatError("Truncated PUP prefix")
    magic, unknown04, unknown08, flags, unknown0b, first_size, second_size = struct.unpack("<IIHBBHH", data[:16])
    if magic != 0xEEF51454:
        raise FirmwareFormatError("Unknown nested PUP magic")
    total = first_size + second_size
    if total < 32 or total > available_size:
        raise FirmwareFormatError("Invalid protected PUP header span")
    return {"magic": "0xeef51454", "unknown04_hex": f"0x{unknown04:08x}",
            "unknown08": unknown08, "flags_raw": flags, "unknown0b": unknown0b,
            "header_part_size": first_size, "hash_part_size": second_size,
            "combined_header_size": total, "plaintext_prefix_bytes": 16,
            "extended_header_state": "protected; requires console decrypt-header operation" if not flags & 1
                else "network/unsupported variant; extended header not interpreted",
            "segments_enumerated": False, "compression": "unknown without decrypted segment flags"}


def range_sha256(stream, offset, length):
    stream.seek(offset)
    digest = hashlib.sha256()
    while length:
        chunk = stream.read(min(length, 1024 * 1024))
        if not chunk:
            raise FirmwareFormatError("Truncated range while hashing")
        digest.update(chunk)
        length -= len(chunk)
    return digest.hexdigest()


def entropy(data):
    counts = Counter(data)
    return -sum((n / len(data)) * math.log2(n / len(data)) for n in counts.values()) if data else 0


def identify_from_xml(digest, size, xml_path):
    """Match exact hash + length to an image of a system_pup, never force_update."""
    xml_path = Path(xml_path)
    root = ET.fromstring(xml_path.read_bytes())
    for system in root.iter("system_pup"):
        for image in system.iter("image"):
            url = (image.text or "").strip()
            segments = urlparse(url).path.split("/")
            package_type = "Update" if "sys_" + digest in segments else "Recovery" if "rec_" + digest in segments else None
            if package_type and int(image.attrib.get("size", -1)) == size:
                return {"version": system.attrib.get("upd_version"),
                        "label": system.attrib.get("label"), "sdk_version": system.attrib.get("sdk_version"),
                        "type": package_type,
                        "identity_method": "exact SHA-256 and size match to archived Sony system_pup image metadata",
                        "source_xml": str(xml_path), "source_xml_sha256": hashlib.sha256(xml_path.read_bytes()).hexdigest(),
                        "image_url": url, "internal_version_decrypted": False}
    return {"version": None, "type": "Unknown", "identity_method": "no matching metadata"}


def scan_signatures(stream, size):
    magics = {"SLB2": b"SLB2", "PUP": bytes.fromhex("5414f5ee"), "ELF": b"\x7fELF",
              "SCE": b"SCE\0", "ZIP": b"PK\x03\x04", "ZSTD": bytes.fromhex("28b52ffd")}
    found = {name: {"count": 0, "first_offsets": []} for name in magics}
    position, tail = 0, b""
    stream.seek(0)
    while position < size:
        chunk = stream.read(min(1024 * 1024, size - position))
        if not chunk:
            raise FirmwareFormatError("Input changed during scan")
        data = tail + chunk
        base = position - len(tail)
        for name, magic in magics.items():
            at = data.find(magic)
            while at != -1:
                found[name]["count"] += 1
                if len(found[name]["first_offsets"]) < 32:
                    found[name]["first_offsets"].append(base + at)
                at = data.find(magic, at + 1)
        tail = data[-3:]
        position += len(chunk)
    return {"note": "Magic matches are candidates only; ciphertext can contain accidental signatures",
            "whole_file_bytes_scanned": size, "matches": found}


def inspect_firmware(path, metadata_xml=None):
    path = Path(path).resolve(strict=True)
    initial_stat = path.stat()
    size = initial_stat.st_size
    with path.open("rb") as stream:
        before_hash = range_sha256(stream, 0, size)
        outer = parse_slb2(stream, size)
        for entry in outer["entries"]:
            prefix = read_at(stream, size, entry["offset"], min(16, entry["size"]))
            entry["sha256"] = range_sha256(stream, entry["offset"], entry["size"])
            entry["prefix_hex"] = prefix.hex()
            if prefix[:4] == bytes.fromhex("5414f5ee"):
                entry["pup_prefix"] = parse_pup_prefix(prefix, entry["size"])
            entry["sample_entropy_bits_per_byte"] = []
            for relative in (16, 0x10000, entry["size"] // 2):
                length = min(65536, entry["size"] - relative)
                if length > 0:
                    sample = read_at(stream, size, entry["offset"] + relative, length)
                    entry["sample_entropy_bits_per_byte"].append({"relative_offset": relative,
                        "sample_bytes": length, "entropy": round(entropy(sample), 6)})
        scan = scan_signatures(stream, size)
        after_hash = range_sha256(stream, 0, size)
    final_stat = path.stat()
    if before_hash != after_hash or initial_stat.st_mtime_ns != final_stat.st_mtime_ns or size != final_stat.st_size:
        raise FirmwareFormatError("Input changed during inspection")
    identity = identify_from_xml(before_hash, size, metadata_xml) if metadata_xml else {"version": None, "type": "Unknown"}
    return {"file": str(path), "size": size, "sha256_before": before_hash,
            "sha256_after": after_hash, "original_unchanged": True, "container": outer,
            "identity": identity, "signature_scan": scan, "usable_kernel_found": False,
            "kernel_assessment": "No decrypted segment table or verified loadable kernel found; no firmware bytes executed",
            "signature_authentication_performed": False}
