# SPDX-License-Identifier: MIT
"""Regression tests for OpenMiniSysCore ELF build, layout and supervision behavior."""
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

LLVM_BIN = Path(r'C:\Program Files\LLVM\bin')
HAS_CLANG = all(shutil.which(tool) or (LLVM_BIN / (tool + '.exe')).exists()
                for tool in ('clang', 'ld.lld', 'llvm-objcopy'))


@unittest.skipUnless(HAS_CLANG and (OMSC_DIR / 'build.py').is_file(), 'requires clang, ld.lld, llvm-objcopy and openminisyscore')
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


if __name__ == '__main__':
    unittest.main()
