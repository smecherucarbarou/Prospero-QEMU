# SPDX-License-Identifier: MIT
"""CPU-executed authored storage/layout fixture in full-system QEMU."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from prospero.tests.test_platform import Guest, QEMU


@unittest.skipUnless(QEMU, 'set PROSPERO_QEMU')
class OpenFwNandGuestTests(unittest.TestCase):
    def build(self, root, verify):
        src = Path(__file__).with_name('guest')
        objects = []
        for name in ('openfw_nand_boot.S', 'openfw_nand_fixture.c'):
            obj = root / (name + '.o')
            subprocess.run([shutil.which('clang') or 'clang', '--target=i386-elf',
                '-O2', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                '-fno-pic', '-mno-sse', '-Wall', '-Wextra', '-Werror',
                f'-DOFND_VERIFY_ONLY={int(verify)}', '-c', str(src / name), '-o', str(obj)], check=True)
            objects.append(str(obj))
        script = root / 'guest.ld'
        script.write_text('ENTRY(_start)\nSECTIONS { . = 0x100000; '
            '.text : { *(.multiboot) *(.text*) } .rodata : { *(.rodata*) } '
            '.data : { *(.data*) } .bss : { *(.bss*) *(COMMON) } }')
        elf = root / 'guest.elf'
        subprocess.run([shutil.which('ld.lld') or 'ld.lld', '-m', 'elf_i386',
                        '-T', str(script), *objects, '-o', str(elf)], check=True)
        return elf

    def execute(self, root, image, verify=False, enabled=True):
        root.mkdir()
        elf = self.build(root, verify)
        args = ['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(elf),
                '-chardev', f'file,id=uart,path={root / "console.log"}',
                '-drive', f'if=none,id=openfw-nand,format=raw,file={image}']
        if enabled:
            args += ['-global', 'prospero-titania-f0.openfw-nand=on']
        g = Guest(args, root)
        try:
            self.assertEqual(g.run_until_stopped(timeout=30), 'paused')
            result = g.q.hmp('xp/10wx 0x210000')
            uart = (root / 'console.log').read_bytes()
            (root / 'result.json').write_text(json.dumps({'hmp': result, 'uart': uart.decode(),
                                                        'enabled': enabled, 'verify_only': verify}, indent=2))
            if enabled:
                self.assertIn('0x00000000 0x00000001 0x00100000 0x00000003', result)
                self.assertIn('0x00000040 0x000001c0', result)
                self.assertIn('0x00000041 0x0000001c', result)
                self.assertEqual(uart, b'G', result)
            else:
                self.assertEqual(uart, b'F', result)
            return g.proc.pid
        finally:
            g.close()

    def test_cpu_storage_layout_archive_and_restart(self):
        capture = os.environ.get('PROSPERO_OPENFW_CAPTURE')
        with tempfile.TemporaryDirectory(prefix='openfw-nand-guest-') as tmp:
            root = Path(capture).resolve() if capture else Path(tmp)
            root.mkdir(parents=True, exist_ok=True)
            image = root / 'authored-flash.img'
            image.write_bytes(bytes([255]) * 1048576)
            first = self.execute(root / 'program', image)
            data = image.read_bytes()
            self.assertEqual(data[:7], b'OFPTv1\0')
            self.assertEqual(data[64 * 2048:64 * 2048 + 7], b'OFARv1\0')
            body = b'OpenFW raw NAND persistence\n'
            self.assertEqual(data[65 * 2048:65 * 2048 + len(body)], body)
            self.assertNotEqual(first, self.execute(root / 'verify', image, verify=True))
            self.assertEqual(image.read_bytes(), data)

    def test_disabled_device_cannot_satisfy_guest_storage_checks(self):
        with tempfile.TemporaryDirectory(prefix='openfw-nand-negative-') as tmp:
            root = Path(tmp)
            image = root / 'flash.img'
            erased = bytes([255]) * 1048576
            image.write_bytes(erased)
            self.execute(root / 'disabled', image, enabled=False)
            self.assertEqual(image.read_bytes(), erased)
