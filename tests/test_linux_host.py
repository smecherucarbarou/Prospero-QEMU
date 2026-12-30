# SPDX-License-Identifier: MIT
"""Synthetic host probes. No build tree, guest data, or Linux installation needed."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/linux-host.py'
spec = importlib.util.spec_from_file_location('linux_host', SCRIPT)
linux = importlib.util.module_from_spec(spec)
spec.loader.exec_module(linux)


class LinuxHostTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def put(self, rel, data=b''):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    @patch.object(linux.shutil, 'which', return_value='git')
    @patch.object(linux, 'query', return_value='pinned')
    def test_source_pins_and_missing_patch(self, query, which):
        lock = {n: {'commit': 'pinned'} for n in ('qemu', 'dtc', 'keycodemapdb')}
        for n in ('setuptools', 'wheel'):
            lock[n] = {'sha256': hashlib.sha256(b'whl').hexdigest(), 'path': n}
            self.put(n, b'whl')
        self.put('tools.lock.json', json.dumps(lock).encode())
        self.put('prospero/qemu/series', b'# comment\r\none.patch\r\n')
        item = self.put('one.patch')
        self.put('scripts/build-prospero-qemu.sh')
        self.put('prospero/qemu/tree/hw/i386/prospero/machine.c')
        for rel in ('dtc/libfdt/fdt.c', 'dtc/meson.build', 'keycodemapdb/data/keymaps.csv',
                    'keycodemapdb/tools/keymap-gen'):
            self.put('q/subprojects/' + rel)
        args = (self.root, self.root, self.root / 'q')
        self.assertEqual(list(linux.sources(*args)), [])
        item.unlink()
        self.put('wheel', b'other')
        query.return_value = None
        errors = list(linux.sources(*args))
        self.assertIn('Missing one.patch', errors)
        self.assertTrue(any('mismatched wheel' in e for e in errors))
        self.assertEqual(sum('Cannot verify' in e for e in errors), 3)

    @patch.object(linux.platform, 'system', return_value='Windows')
    @patch.object(linux, 'query', side_effect=AssertionError)
    def test_other_os_skips_native_probes(self, query, system):
        self.assertIn('require Linux', next(linux.host(True)))

    @patch.object(linux.platform, 'machine', return_value='x86_64')
    @patch.object(linux.platform, 'system', return_value='Linux')
    @patch.object(linux.shutil, 'which', return_value='tool')
    @patch.object(linux.importlib.util, 'find_spec', return_value=True)
    @patch.object(linux, 'query')
    def test_interactive_dependencies(self, query, *unused):
        query.side_effect = lambda *a: None if 'sdl2' in a else ''
        self.assertEqual(list(linux.host(False)), [])
        self.assertEqual(len(list(linux.host(True))), 2)
        query.side_effect = lambda *a: '--with-python=/usr' if a[0] == 'gdb' else ''
        self.assertEqual(list(linux.host(True)), [])

    def test_elf_and_generated_headers(self):
        self.put('out/x86_64-softmmu-config-devices.h', b'#define CONFIG_PROSPERO 1\n')
        self.put('out/x86_64-softmmu-config-target.h', b'#define CONFIG_TCG 1\n')
        self.put('out/config-host.h', b'#undef CONFIG_SDL\n')
        elf = b'\x7fELF\x02\x01\x01' + bytes(9) + b'\x03\x00\x3e\x00' + bytes(44)
        plugin = self.put('out/contrib/plugins/libprospero-mon.so', elf)
        self.put('out/qemu-system-x86_64', elf).chmod(0o755)
        self.put('out/qemu-img', elf).chmod(0o755)
        self.assertEqual(list(linux.artifacts(self.root, False)), [])
        self.assertIn('CONFIG_SDL', next(linux.artifacts(self.root, True)))
        self.put('out/config-host.h', b'#define CONFIG_SDL\n')
        self.assertEqual(list(linux.artifacts(self.root, True)), [])
        self.put('tools/qemu-img', b'MZ')
        plugin.write_bytes(elf[:18] + b'\xb7\x00' + elf[20:])
        self.assertEqual(len(list(linux.artifacts(self.root, True))), 2)


if __name__ == '__main__':
    unittest.main()
