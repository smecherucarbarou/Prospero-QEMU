import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from ps5lab.harness import ROOT


class OverlaySeriesTests(unittest.TestCase):
    def test_overlapping_series_is_idempotent_and_refuses_unrelated_edits_atomically(self):
        spec=importlib.util.spec_from_file_location('prepare_qemu',ROOT/'scripts/prepare_qemu.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        paths=sorted({line[6:] for p in (ROOT/'qemu-overlay/patches').glob('*.patch')
                      for line in p.read_text().splitlines() if line.startswith('--- a/')})
        pristine={p:subprocess.check_output(['git','-C',str(ROOT/'third_party/qemu'),'show','HEAD:'+p]) for p in paths}
        expected={p:(ROOT/'third_party/qemu'/p).read_bytes().replace(b'\r\n',b'\n') for p in paths}
        with tempfile.TemporaryDirectory(prefix='ps5lab-overlay-test-') as scratch:
            scratch=Path(scratch)
            for p in paths:
                target=scratch/p;target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(pristine[p])
            with patch.object(module.subprocess,'check_output',side_effect=lambda argv:pristine[argv[-1][5:]]):
                module.apply_cpu_overlay(scratch)
                self.assertEqual({p:(scratch/p).read_bytes() for p in paths},expected)
                module.apply_cpu_overlay(scratch)
                target=scratch/'target/i386/cpu.h';target.write_bytes(target.read_bytes()+b'/* unrelated edit */\n')
                before={p:(scratch/p).read_bytes() for p in paths}
                with self.assertRaisesRegex(SystemExit,'Refusing unrelated CPU source changes'):
                    module.apply_cpu_overlay(scratch)
                self.assertEqual({p:(scratch/p).read_bytes() for p in paths},before)


if __name__=='__main__':unittest.main()
