import copy
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
from ps5lab.boot import (BootInputError, ROOT, analyze_boot, inspect_image, run_boot,
                         validate_images, validate_profile)
from ps5lab.harness import sha256


def base_profile():
    return json.loads((ROOT / "configs/boot/lab-dmap.json").read_text())


class BootPreflightTests(unittest.TestCase):
    def test_memory_contract_rejects_noncanonical_overlap_and_fractional_addresses(self):
        for changes in ({"dmap_base": "0x0001000000000000"}, {"info_phys": "0x80000"},
                        {"tables_phys": 1.5}, {"kernel_va": "0xffffffff80000000"}):
            p = base_profile(); p["memory"].update(changes)
            with self.subTest(changes=changes), self.assertRaises(BootInputError): validate_profile(p)

    def test_configured_cpu_determinism_and_model_validation(self):
        p = base_profile(); p["cpu"]["count"] = 2
        with self.assertRaises(BootInputError): validate_profile(p)
        p["deterministic"] = False
        self.assertEqual(validate_profile(p)["cpu"]["count"], 2)
        p["cpu"]["model"] = "EPYC,unexpected=on"
        with self.assertRaises(BootInputError): validate_profile(p)

    def test_elf_loader_structural_bounds_and_entry(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "loader.elf"
            data = bytearray(512); data[:7] = b"\x7fELF\x01\x01\x01"
            struct.pack_into("<HHIIIIIHHHHHH", data, 16, 2, 3, 1, 0x100100, 52, 0, 0, 52, 32, 1, 0, 0, 0)
            struct.pack_into("<8I", data, 52, 1, 0, 0x100000, 0x100000, 512, 512, 5, 4096)
            struct.pack_into("<III", data, 128, 0x1BADB002, 3, (-0x1BADB005) & 0xFFFFFFFF)
            path.write_bytes(data)
            self.assertEqual(inspect_image(path)["kind"], "elf32")
            struct.pack_into("<I", data, 52 + 16, 513)
            path.write_bytes(data)
            with self.assertRaises(BootInputError): inspect_image(path)

    def test_container_and_integrity_rejected_before_process_creation(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            pup = folder / "input.PUP"; pup.write_bytes(b"SLB2" + bytes(508))
            manifest = {"contract": "ps5lab-handoff-v1",
                "loader": {"path": pup.name, "bytes": 512, "sha256": sha256(pup), "provenance": "test"},
                "kernel": {"path": pup.name, "bytes": 512, "sha256": sha256(pup), "provenance": "test"}}
            path = folder / "images.json"; path.write_text(json.dumps(manifest))
            with patch("ps5lab.boot.QemuSession", side_effect=AssertionError("must not launch")):
                with self.assertRaisesRegex(BootInputError, "PUP/SELF"): run_boot(base_profile(), path)
            pup.write_bytes(b"RAW!" + bytes(508)); path.write_text(json.dumps(manifest))
            with self.assertRaisesRegex(BootInputError, "integrity"): validate_images(validate_profile(base_profile()), path)
            pup.write_bytes(b"\x1f\x8b" + bytes(510))
            for item in manifest.values():
                if isinstance(item, dict): item["sha256"] = sha256(pup)
            path.write_text(json.dumps(manifest))
            with self.assertRaisesRegex(BootInputError, "Compressed archive"):
                validate_images(validate_profile(base_profile()), path)

    def test_kernel_cannot_cross_initial_kva_even_when_ram_is_large_enough(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            loader = bytearray(512)
            magic, flags = 0x1BADB002, 0x10003
            struct.pack_into("<8I", loader, 0, magic, flags, (-magic-flags) & 0xFFFFFFFF,
                             0x100000, 0x100000, 0x100200, 0x100200, 0x100020)
            (folder / "loader.bin").write_bytes(loader)
            (folder / "kernel.bin").write_bytes(bytes(3 * 1024 * 1024))
            p = base_profile()
            p["memory"].update(ram_mib=2048, kernel_phys=0x3FE00000,
                               kernel_va=0xFFFFFFFFBFE00000, kernel_entry=0xFFFFFFFFBFE00100)
            manifest = {"contract": p["contract"]}
            for role in ("loader", "kernel"):
                image = folder / f"{role}.bin"
                manifest[role] = {"path": image.name, "bytes": image.stat().st_size,
                                  "sha256": sha256(image), "provenance": "own fixture"}
            path = folder / "images.json"; path.write_text(json.dumps(manifest))
            with self.assertRaisesRegex(BootInputError, "KVA mapping"):
                validate_images(validate_profile(p), path)


class BootFailureAnalysisTests(unittest.TestCase):
    def test_fault_fingerprint_stable_without_run_ids_or_host_addresses(self):
        debug = "BOOT:tsc-msr-coherent\nBOOT:FAULT vector=000000000000000e error=0000000000000000 rip=ffffffff9e642bf0 cr2=ffff8e77c101010c rcx=00000000003d0900\n"
        a = analyze_boot(debug, "123@1.0:ps5lab_titania_read offset=0xc value=0x0 size=4", 35, None)
        b = analyze_boot(debug, "999@5.0:ps5lab_titania_read offset=0xc value=0x0 size=4", 35, None)
        self.assertEqual(a["fingerprint"], b["fingerprint"])
        self.assertEqual(a["first_fault"]["cr2"], 0xFFFF8E77C101010C)
        self.assertEqual(a["reason"], "cpu-fault")

    def test_qemu_fatal_and_silence_not_completed(self):
        result = analyze_boot("BOOT:kernel-entry64\n", "", 1, None, "qemu: Bad icount read\n")
        self.assertEqual(result["reason"], "qemu-fatal")
        self.assertEqual(analyze_boot("", "", None, "timeout")["reason"], "timeout")

    def test_firmware_exception_captured_without_payload_fault_handler(self):
        trace = "check_exception old: 0xffffffff new 0xd\n 0: v=0d e=0000 i=0 cpl=0 IP=0008:00000000000eabcd pc=000eabcd\nCR0=00000011 CR2=0000000000000000 CR3=00000000\n"
        result = analyze_boot("", trace, 0, None)
        self.assertEqual(result["first_fault"]["vector"], 13)
        self.assertEqual(result["first_fault"]["rip"], 0xEABCD)
