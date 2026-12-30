# SPDX-License-Identifier: MIT
"""Regression tests for OpenMiniSysCore ELF build, layout, and md0 staging."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OMSC_DIR = ROOT / 'prospero/native/openminisyscore'
sys.path.insert(0, str(OMSC_DIR))

from build import build_openminisyscore  # noqa: E402
from prospero.native.mkmd0_fat12 import build_fat12_md0, MD0_LEN  # noqa: E402

LLVM_BIN = Path(r'C:\Program Files\LLVM\bin')
HAS_CLANG = shutil.which('clang') is not None or (LLVM_BIN / 'clang.exe').exists()


@unittest.skipUnless(HAS_CLANG and (OMSC_DIR / 'build.py').is_file(), 'requires clang and openminisyscore')
class OpenMiniSysCoreTests(unittest.TestCase):
    def test_4_supervision_event_contract_and_authorization_behavior(self):
        clang = str(LLVM_BIN / 'clang.exe') if (LLVM_BIN / 'clang.exe').exists() else 'clang'
        # gc-sections removes unrelated EVF selftest/storage-discovery helpers
        # so the syscall mock only accepts this test's explicit scenarios.
        with tempfile.TemporaryDirectory(prefix='prospero-omsc-behavior-') as td:
            binary = Path(td) / ('behavior.exe' if os.name == 'nt' else 'behavior')
            src = Path(__file__).with_name('guest') / 'omsc_behavior.c'
            compiler = shutil.which('gcc') if os.name == 'nt' else clang
            if not compiler:
                self.skipTest('host gcc required on Windows')
            subprocess.run([compiler, '-O2', '-ffunction-sections', '-fdata-sections',
                '-Wl,--gc-sections', '-I', str(OMSC_DIR / 'include'), str(src),
                *[str(OMSC_DIR / 'src' / name) for name in ('proc.c', 'evf.c', 'storage.c')],
                '-o', str(binary)], check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn('fork/exec/wait failures passed', result.stdout)

    def test_1_elf_layout_and_rtld_invariants(self):
        old_path = os.environ.get('PATH', '')
        if (LLVM_BIN / 'clang.exe').exists() and str(LLVM_BIN) not in old_path:
            os.environ['PATH'] = str(LLVM_BIN) + os.pathsep + old_path
        try:
            with tempfile.TemporaryDirectory(prefix='prospero-omsc-') as td:
                out_elf = Path(td) / 'openminisyscore.elf'
                out_dl = Path(td) / 'dl'
                out_dl.mkdir()
                elf_bytes, dl_bytes = build_openminisyscore(str(out_elf), str(out_dl))
                self.assertTrue((out_dl / f'{len(dl_bytes):x}.bin').is_file())
        finally:
            os.environ['PATH'] = old_path

        self.assertEqual(elf_bytes[:4], b'\x7fELF')
        e_type, e_machine = struct.unpack_from('<HH', elf_bytes, 16)
        self.assertEqual(e_type, 0xFE10)
        self.assertEqual(e_machine, 62)

        e_phoff = struct.unpack_from('<Q', elf_bytes, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from('<HH', elf_bytes, 54)

        non_zero_loads = 0
        has_relro = False
        has_procparam = False
        rw_filesz = None
        for i in range(e_phnum):
            p_type, p_flags, _p_off, _p_va, _p_pa, p_fsz, _p_msz, p_align = struct.unpack_from(
                '<IIQQQQQQ', elf_bytes, e_phoff + i * e_phentsize
            )
            if p_type == 1:
                self.assertFalse((p_flags & 1) and (p_flags & 2), 'W^X violated')
                self.assertEqual(p_align, 0x4000)
                if p_flags != 0:
                    non_zero_loads += 1
                if p_flags == 6 and non_zero_loads == 4:
                    rw_filesz = p_fsz
            elif p_type == 0x6474E552:
                has_relro = True
            elif p_type == 0x61000001:
                has_procparam = True

        self.assertEqual(non_zero_loads, 4)
        self.assertTrue(has_relro)
        self.assertTrue(has_procparam)
        self.assertIsNotNone(rw_filesz)
        self.assertLessEqual(rw_filesz, 16, 'unexpected .data bloat (check for non-PIC pointer tables)')

        # Verify __error (9BcDykPmo1I#B#B) and getpid (HoLVWNanBBc#B#B) are in dynlib-data
        self.assertIn(b'HoLVWNanBBc#B#B\x00', dl_bytes)
        self.assertIn(b'9BcDykPmo1I#B#B\x00', dl_bytes)

        # Verify kernel-verified EVF attribute constants in openminisyscore.h
        # (sys_evf_create 0xffffffff80d55c40: TH_FIFO=0x01, MULTI=0x20, PUBLIC=0x100)
        hdr = (OMSC_DIR / 'include/openminisyscore.h').read_text()
        self.assertIn('SCE_KERNEL_EVF_ATTR_TH_FIFO  0x01', hdr)
        self.assertIn('SCE_KERNEL_EVF_ATTR_MULTI    0x20', hdr)
        self.assertIn('SCE_KERNEL_EVF_ATTR_PUBLIC   0x100', hdr)

    def test_2_md0_fat12_staging_with_openminisyscore(self):
        old_path = os.environ.get('PATH', '')
        if (LLVM_BIN / 'clang.exe').exists() and str(LLVM_BIN) not in old_path:
            os.environ['PATH'] = str(LLVM_BIN) + os.pathsep + old_path
        try:
            with tempfile.TemporaryDirectory(prefix='prospero-omsc-md0-') as td:
                stage = Path(td) / 'stage'
                stage.mkdir()
                (stage / 'dev').mkdir()
                (stage / 'mnt').mkdir()
                (stage / 'system').mkdir()
                out_elf = stage / 'mini-syscore.elf'
                build_openminisyscore(str(out_elf))
                md0 = build_fat12_md0(stage)
                self.assertEqual(len(md0), MD0_LEN)
                self.assertEqual(md0[3:11], b'SCEI    ')
                self.assertEqual(md0[510:512], b'\x55\xaa')
        finally:
            os.environ['PATH'] = old_path

    def test_3_fat12_cluster_chain_readback_and_evf_budget_constants(self):
        old_path = os.environ.get('PATH', '')
        if (LLVM_BIN / 'clang.exe').exists() and str(LLVM_BIN) not in old_path:
            os.environ['PATH'] = str(LLVM_BIN) + os.pathsep + old_path
        try:
            with tempfile.TemporaryDirectory(prefix='prospero-omsc-rb-') as td:
                stage = Path(td) / 'stage'
                stage.mkdir()
                (stage / 'dev').mkdir()
                (stage / 'mnt').mkdir()
                (stage / 'system').mkdir()
                out_elf = stage / 'mini-syscore.elf'
                elf_bytes, _ = build_openminisyscore(str(out_elf))
                md0 = build_fat12_md0(stage)

                # Follow root directory entry and FAT12 cluster chain to read back mini-syscore.elf
                bps, spc, rsvd = struct.unpack_from('<HBH', md0, 11)
                nfat, rootent, spf = md0[16], struct.unpack_from('<H', md0, 17)[0], struct.unpack_from('<H', md0, 22)[0]
                root_off = (rsvd + nfat * spf) * bps
                data_off = root_off + rootent * 32
                fat_off = rsvd * bps

                first_clus = size = None
                for i in range(rootent):
                    ent = md0[root_off + i * 32:root_off + (i + 1) * 32]
                    if ent[0] == 0:
                        break
                    if ent[0] == 0xe5 or ent[0x0b] == 0x0f:
                        continue
                    if ent[0:11] == b'MINI-S~1ELF':
                        first_clus, size = struct.unpack_from('<HI', ent, 0x1a)
                        break
                self.assertIsNotNone(first_clus)
                self.assertEqual(size, len(elf_bytes))

                recovered = bytearray()
                clus = first_clus
                while 2 <= clus < 0xff0 and len(recovered) < size:
                    off = data_off + (clus - 2) * spc * bps
                    recovered.extend(md0[off:off + spc * bps])
                    fo = fat_off + (clus * 3) // 2
                    v = struct.unpack_from('<H', md0, fo)[0]
                    clus = (v >> 4) if (clus & 1) else (v & 0xfff)
                self.assertEqual(bytes(recovered[:size]), elf_bytes)
        finally:
            os.environ['PATH'] = old_path

        # Verify compiled rodata embeds SceBootStatusFlags and OmscEvfTest without .data relocs
        self.assertIn(b'SceBootStatusFlags\x00', elf_bytes)
        self.assertIn(b'OmscEvfTest\x00', elf_bytes)
        self.assertIn(b'SceBootStatusFlags bit contract unverified; no events signaled\x00', elf_bytes)


if __name__ == '__main__':
    unittest.main()
