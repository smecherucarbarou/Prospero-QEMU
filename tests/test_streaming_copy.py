"""Export failures must never destroy a previous capture or allocate a whole file."""
import gzip
import hashlib
import json
from pathlib import Path
import tempfile
import tracemalloc
import unittest
from unittest.mock import patch
from ps5lab.artifacts import copy_stream, gzip_stream, export_artifacts, file_digest, stream_tail
from ps5lab.harness import write_json


class StreamingExportTests(unittest.TestCase):
    def test_copy_gzip_empty_nonempty_repeat_and_samefile(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory)/'source'; target = Path(directory)/'target'
            for data in (b'', b'abc\0\xff'*3000):
                source.write_bytes(data)
                expected = len(data), hashlib.sha256(data).hexdigest()
                for operation in (copy_stream, gzip_stream):
                    self.assertEqual(operation(source, target, 31), expected)
                    stamp = target.stat().st_mtime_ns
                    self.assertEqual(operation(source, target, 31), expected)
                    self.assertEqual(target.stat().st_mtime_ns, stamp)
                    self.assertEqual(gzip.decompress(target.read_bytes()) if operation == gzip_stream else target.read_bytes(), data)
                self.assertEqual(copy_stream(source, source), expected)
                with self.assertRaises(ValueError): gzip_stream(source, source)
            for operation in (copy_stream, gzip_stream):
                with self.assertRaises(ValueError): operation(source, target, 0)
                with self.assertRaises(FileNotFoundError): operation(source.with_name('missing'), target)

    def test_corrupt_postimage_or_interruption_preserves_destination(self):
        with tempfile.TemporaryDirectory() as directory:
            source=Path(directory)/'source'; target=Path(directory)/'target'
            source.write_bytes(b'new'); target.write_bytes(b'old')
            # Expected source digest, existing destination digest, failed postimage.
            for operation in (copy_stream, gzip_stream):
                with patch('ps5lab.artifacts.stream_digest', side_effect=[file_digest(source), (3,'old'), (3,'bad')]):
                    with self.assertRaises(ValueError): operation(source,target)
                self.assertEqual(target.read_bytes(),b'old')
                with patch('ps5lab.artifacts.os.fsync',side_effect=KeyboardInterrupt):
                    with self.assertRaises(KeyboardInterrupt): operation(source,target)
                self.assertEqual(target.read_bytes(),b'old')
                self.assertEqual(list(Path(directory).glob('*.partial')),[])
            with self.assertRaises(TypeError): write_json(target, {'unserializable':object()})
            self.assertEqual(target.read_bytes(),b'old')

    def test_large_copy_and_gzip_are_bounded_and_never_read_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            source=Path(directory)/'source'; target=Path(directory)/'target'
            with source.open('wb') as output:
                for _ in range(96):output.write(b'\xa7'*(1<<20))
            tracemalloc.start()
            try:
                with patch.object(Path,'read_bytes',side_effect=AssertionError('whole file read')):
                    copy_stream(source,target,65536)
                    gzip_stream(source,target.with_suffix('.gz'),65536)
                self.assertLess(tracemalloc.get_traced_memory()[1],4<<20)
            finally:tracemalloc.stop()

    def test_recovery_receipts_and_partial_completion(self):
        with tempfile.TemporaryDirectory() as directory:
            stage=Path(directory)/'stage'; output=Path(directory)/'export'; stage.mkdir()
            (stage/'report.json').write_text('{"steps":[]}')
            (stage/'stderr.log').write_bytes(b'')
            (stage/'qmp.json').write_text('[]')
            with patch('ps5lab.artifacts.copy_stream',side_effect=OSError('disk full')):
                with self.assertRaises(OSError):export_artifacts(stage,output,compact=True,names=['report.json','stderr.log'])
            receipt=json.loads((output/'export-receipt.json').read_text())
            self.assertFalse(receipt['complete']); self.assertTrue(receipt['artifacts']['report.json']['verified'])
            stamp=(output/'report.json.gz').stat().st_mtime_ns
            receipt=export_artifacts(stage,output,compact=True)
            self.assertTrue(receipt['complete']); self.assertFalse(receipt['replay_verification_completed'])
            self.assertEqual((output/'report.json.gz').stat().st_mtime_ns,stamp)
            self.assertFalse((output/'report.json').exists())
            self.assertEqual(b''.join(stream_tail(stage/'report.json',2,3)),b'steps":[]}')
            with self.assertRaises(ValueError):export_artifacts(stage,stage)
