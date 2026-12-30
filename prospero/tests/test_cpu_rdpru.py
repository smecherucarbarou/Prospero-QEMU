# SPDX-License-Identifier: MIT
"""Host-only WHPX RDPRU regression. Needs Git, GCC and the pinned QEMU tree.

Set PROSPERO_CPU_SRC to test an existing patched QEMU source directory.
The default rebuilds just two C files from the series in a temporary directory.
No Windows hypervisor, guest image or running emulator is required.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
WHPX = 'target/i386/whpx/whpx-all.c'
MSR = 'target/i386/ps5lab-msr.c'


def sources(tmp):
    if path := os.getenv('PROSPERO_CPU_SRC'):
        return Path(path)
    upstream = Path(os.getenv('QEMU_UPSTREAM', ROOT / 'third_party/qemu'))
    if not upstream.is_dir() or not shutil.which('git'):
        raise unittest.SkipTest('need Git and QEMU_UPSTREAM or PROSPERO_CPU_SRC')
    (tmp / WHPX).parent.mkdir(parents=True)
    (tmp / WHPX).write_bytes(subprocess.check_output(
        ['git', '-C', upstream, 'show', '98b060d:' + WHPX]))
    for line in (ROOT / 'prospero/qemu/series').read_text().splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        patch = ROOT / line.strip()
        data = patch.read_bytes()
        if any(('+++ b/' + path).encode() in data for path in (WHPX, MSR)):
            subprocess.run(['git', 'apply', '--no-index', '--include=' + WHPX,
                            '--include=' + MSR, patch], cwd=tmp, check=True)
    return tmp


def section(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


class TestCpuRdpru(unittest.TestCase):
    def test_whpx_counters(self):
        cc = shutil.which(os.getenv('CC', 'gcc'))
        if not cc:
            self.skipTest('host C compiler not found')
        with tempfile.TemporaryDirectory() as temp:
            tmp = Path(temp)
            src = sources(tmp)
            whpx = (src / WHPX).read_text(encoding='utf-8')
            msr = (src / MSR).read_text(encoding='utf-8')
            # Compile the actual decoder, instruction handler and MSR model.
            (tmp / 'cpu.inc').write_text(
                section(msr, 'X86MsrResult x86_ps5lab_rdmsr(',
                        '/*\n * QEMU-owned architectural MSRs') +
                section(whpx, 'static uint64_t whpx_qemu_tsc(',
                        'static int whpx_handle_rdtsc(') +
                section(whpx, 'typedef struct WhpxUdInsn {',
                        'static int whpx_handle_ud('), encoding='utf-8')
            exe = tmp / 'rdpru.exe'
            subprocess.run([cc, '-std=gnu11', '-O2', '-Wall', '-Werror',
                            '-I', tmp, Path(__file__).with_suffix('.c'),
                            '-o', exe], check=True)
            subprocess.run([exe], check=True)
