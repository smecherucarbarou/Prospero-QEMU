import json
from pathlib import Path
import tempfile
import unittest

from ps5lab.harness import sha256
from ps5lab.kernel_launch import snapshot_inputs, validate_input_record


class KernelInputTests(unittest.TestCase):
    def test_hash_match_alone_is_not_a_provenance_or_execution_record(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            image = folder/'own.bin'; image.write_bytes(b'original fixture')
            record = folder/'record.json'
            for content in ({}, {'execution_authorized': True},
                    {'execution_authorized': True, 'permitted_use': 'authored test', 'artifacts': []},
                    {'execution_authorized': True, 'permitted_use': 'authored test', 'artifacts': {'kernel': {'sha256': sha256(image)}}}):
                record.write_text(json.dumps(content))
                with self.subTest(content=content), self.assertRaises(ValueError):
                    validate_input_record(record, {'kernel': image})
            content = dict(execution_authorized=True, permitted_use='execute our own fixture',
                           artifacts=dict(kernel=dict(sha256=sha256(image), provenance='created in this test')))
            record.write_text(json.dumps(content))
            self.assertEqual(validate_input_record(record, {'kernel': image}), content)
            image.write_bytes(b'changed')
            with self.assertRaises(ValueError):
                validate_input_record(record, {'kernel': image})

    def test_private_snapshot_rejects_change_before_launch_and_never_overwrites(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder); run = folder/'run'; run.mkdir()
            source = folder/'original.bin'; source.write_bytes(b'original input')
            digest = sha256(source)
            paths = snapshot_inputs({'kernel':source}, {'kernel':digest}, run)
            self.assertEqual(Path(paths['kernel']).read_bytes(), source.read_bytes())
            with self.assertRaises(ValueError):
                snapshot_inputs({'kernel':source}, {'kernel':digest}, run)
            self.assertEqual(source.read_bytes(), b'original input')
            run2 = folder/'race'; run2.mkdir()
            source.write_bytes(b'changed after verification')
            with self.assertRaisesRegex(ValueError, 'changed before'):
                snapshot_inputs({'kernel':source}, {'kernel':digest}, run2)
