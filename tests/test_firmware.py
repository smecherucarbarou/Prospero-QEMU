import io
import struct
import tempfile
from pathlib import Path
import unittest
from ps5lab.firmware import FirmwareFormatError, identify_from_xml, parse_pup_prefix, parse_slb2, scan_signatures


def image(name=b"PS5UPDATE1.PUP", block=2, length=16, count=1):
    data = bytearray(1536)
    struct.pack_into("<5I", data, 0, 0x32424C53, 3, 0x10000, count, 3)
    struct.pack_into("<II8s32s", data, 32, block, length, bytes(8), name)
    return data


class FirmwareTests(unittest.TestCase):
    def parse(self, data):
        return parse_slb2(io.BytesIO(data), len(data))

    def test_real_layout_uses_table_20_and_block_units(self):
        entry = self.parse(image())["entries"][0]
        self.assertEqual(entry["offset"], 1024)
        self.assertEqual(entry["name"], "PS5UPDATE1.PUP")

    def test_truncated_and_excessive_count_rejected(self):
        for data in (b"SLB2", image(count=0xFFFFFFFF)):
            with self.subTest(length=len(data)), self.assertRaises(FirmwareFormatError):
                self.parse(data)

    def test_unknown_version_rejected(self):
        data = image()
        struct.pack_into("<I", data, 4, 999)
        with self.assertRaisesRegex(FirmwareFormatError, "Unsupported"):
            self.parse(data)

    def test_out_of_range_and_header_overlap_rejected(self):
        for block, length in ((4, 16), (0, 16), (2, 1000)):
            with self.subTest(block=block, length=length), self.assertRaises(FirmwareFormatError):
                self.parse(image(block=block, length=length))

    def test_names_cannot_escape_or_duplicate(self):
        with self.assertRaises(FirmwareFormatError):
            self.parse(image(name=b"../evil"))
        data = image(count=2)
        data[80:128] = data[32:80]
        with self.assertRaises(FirmwareFormatError):
            self.parse(data)

    def test_overlapping_entries_rejected(self):
        data = image(count=2)
        struct.pack_into("<II8s32s", data, 80, 2, 32, bytes(8), b"other")
        with self.assertRaises(FirmwareFormatError):
            self.parse(data)

    def test_protected_header_not_misread_as_plaintext_segments(self):
        prefix = bytes.fromhex("5414f5ee1001013204000000b005e00d")
        result = parse_pup_prefix(prefix + bytes(32), 10000)
        self.assertEqual(result["combined_header_size"], 5008)
        self.assertFalse(result["segments_enumerated"])
        self.assertNotIn("version", result)

    def test_protected_header_span_checked(self):
        with self.assertRaises(FirmwareFormatError):
            parse_pup_prefix(bytes.fromhex("5414f5ee1001013204000000b005e00d"), 1024)

    def test_metadata_match_uses_image_hash_size_and_parent(self):
        xml = '<update_data_list><force_update><system upd_version="99"/></force_update><system_pup upd_version="13.60.00.00" label="label"><update_data><image size="1536">https://sony/sys_abc/PS5UPDATE.PUP</image></update_data></system_pup></update_data_list>'
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "metadata.xml"
            path.write_text(xml)
            found = identify_from_xml("abc", 1536, path)
            self.assertEqual(found["type"], "Update")
            self.assertEqual(found["version"], "13.60.00.00")
            self.assertIsNone(identify_from_xml("abc", 1537, path)["version"])

    def test_signature_at_chunk_boundary_not_lost_or_duplicated(self):
        data = bytes(1024 * 1024 - 2) + b"SLB2" + bytes(16)
        result = scan_signatures(io.BytesIO(data), len(data))
        self.assertEqual(result["matches"]["SLB2"], {"count": 1, "first_offsets": [1024 * 1024 - 2]})
