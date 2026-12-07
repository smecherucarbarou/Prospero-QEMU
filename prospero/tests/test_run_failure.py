# SPDX-License-Identifier: MIT
"""A launcher failure must not look like a successful bounded capture."""
import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from prospero import run


class TestRunFailure(unittest.TestCase):
    def test_child_startup_failure_keeps_stderr_and_returns_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            points = root / 'points.txt'
            points.write_text('')
            manifest = dict(ram_bytes=1 << 20, blobs=[], kernel_sha256='fixture',
                            laboratory_choices={})
            loader = dict(path='unused', exception_stop=0, e820_mismatch=0)
            qmp = run.Qmp
            # Use a real child process which rejects QEMU's CLI and exits.
            # Only handoff preparation and the connection deadline are fixtures.
            with patch.object(run, 'prepare_inputs', return_value=(root, manifest, loader)), \
                    patch.object(run, 'Qmp', side_effect=lambda port: qmp(port, timeout=0.1)), \
                    patch.dict(run.os.environ), contextlib.redirect_stdout(io.StringIO()):
                result = run.main(['--qemu', sys.executable, '--milestones', str(points),
                                   '--kernel', str(points),
                                   '--out', str(root / 'run'), '--uart-archive='])
            summary = json.loads((root / 'run/summary.json').read_text())
            self.assertEqual(result, 1)
            self.assertEqual(summary['stop'], 'observer-error')
            self.assertIn('observer_error', summary)
            self.assertNotEqual(summary['qemu_returncode'], 0)
            self.assertEqual(summary['console_bytes'], 0)
            self.assertIsNone(summary['monitor_summary'])
            self.assertTrue((root / 'run/stderr.log').read_bytes())
