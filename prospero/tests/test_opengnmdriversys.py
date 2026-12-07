# SPDX-License-Identifier: MIT
"""Independent encoder executes on a guest CPU in full-system QEMU only.

An opt-in synthetic SDMA test and a disabled-engine negative control;
neither is native Sony graphics or an authorization milestone.
"""
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from prospero.tests.test_platform import Guest, QEMU, ROOT


@unittest.skipUnless(QEMU, 'set PROSPERO_QEMU')
class OpenGnmDriverSysTests(unittest.TestCase):
    def run_encoder(self, enabled):
        with tempfile.TemporaryDirectory(prefix='prospero-ogds-') as td:
            tmp = Path(td)
            library = ROOT / 'prospero/native/opengnmdriversys'
            guest = Path(__file__).with_name('guest')
            objects = []
            cc = shutil.which('clang') or 'clang'
            for source in (library / 'src/sdma.c', guest / 'ogds_fixture.c', guest / 'ogds_boot.S'):
                obj = tmp / (source.stem + '.o')
                subprocess.run([cc, '--target=i386-elf', '-O2', '-ffreestanding',
                    '-fno-builtin', '-fno-stack-protector', '-fno-pic', '-mno-sse',
                    '-Wall', '-Wextra', '-Werror', '-I', str(library / 'include'),
                    '-DOGDS_EXPECT_ENGINE=%d' % enabled, '-c', str(source), '-o', str(obj)], check=True)
                objects.append(str(obj))
            script = tmp / 'guest.ld'
            script.write_text('ENTRY(_start)\nSECTIONS { . = 0x100000; '
                '.text : { *(.multiboot) *(.text*) } .rodata : { *(.rodata*) } '
                '.data : { *(.data*) } .bss : { *(.bss*) *(COMMON) } }')
            elf = tmp / 'guest.elf'
            subprocess.run([shutil.which('ld.lld') or 'ld.lld', '-m', 'elf_i386',
                            '-T', str(script), *objects, '-o', str(elf)], check=True)
            args = ['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(elf),
                    '-chardev', f'file,id=uart,path={tmp / "console.log"}']
            if enabled:
                args += ['-global', 'prospero-gpu.synthetic-engines=on']
            g = Guest(args, tmp)
            try:
                self.assertEqual(g.run_until_stopped(), 'paused')
                observed = g.q.hmp('xp/4wx 0x210000')
                self.assertIn('0x00000000 0x00000009 0x0000000b', observed)
                self.assertIn('0x12345678' if enabled else '0x00000000', observed)
                state = json.loads(g.q.cmd('qom-get', path='/machine/prospero-gpu', property='command-state'))
                self.assertEqual(state['enabled'], bool(enabled))
                self.assertEqual(state['packets'], 2 if enabled else 0)
                self.assertEqual((tmp / 'console.log').read_bytes(), b'G')
            finally:
                g.close()

    def test_guest_encoder_bounds_and_real_synthetic_copy_fence(self):
        self.run_encoder(True)

    def test_encoder_does_not_fabricate_completion_with_engine_disabled(self):
        self.run_encoder(False)
