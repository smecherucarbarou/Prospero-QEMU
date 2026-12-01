from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock
from ps5lab.checkpoint import save_checkpoint,load_checkpoint


class CheckpointAdmissionTests(unittest.TestCase):
    def test_existing_state_and_running_guest_are_rejected_before_migration(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'vmstate';path.write_bytes(b'evidence')
            session=Mock();remote=Mock()
            with self.assertRaises(FileExistsError):save_checkpoint(session,remote,path)
            session.qmp.assert_not_called();self.assertEqual(path.read_bytes(),b'evidence')
            path.unlink();session.qmp.return_value={'running':True}
            with self.assertRaisesRegex(ValueError,'stopped guest'):save_checkpoint(session,remote,path)
            self.assertEqual(session.qmp.call_count,1);remote.architectural_registers.assert_not_called()

    def test_wrong_binary_is_rejected_before_receiving_state(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'qemu';path.write_bytes(b'changed')
            session=Mock();session.argv=[str(path)]
            with self.assertRaisesRegex(ValueError,'digest differs'):
                load_checkpoint(session,Mock(),dict(path=str(path),qemu_sha256='wrong',sha256='wrong'))
            session.qmp.assert_not_called()
