"""The synthetic path must enforce the same snapshot integrity as strict runs."""
import hashlib
import importlib.util
from pathlib import Path
import tempfile
import unittest

spec=importlib.util.spec_from_file_location('capture_verifier',Path(__file__).resolve().parents[1]/'scripts/verify-globe-preload.py')
verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)


class CaptureIntegrityTests(unittest.TestCase):
    def check_snapshot(self,permissions,after,writes):
        with tempfile.TemporaryDirectory() as directory:
            run=Path(directory);raw=b'original'
            (run/'before-1.bin').write_bytes(raw);(run/'after-1.bin').write_bytes(after)
            segment=dict(index=1,source_offset=0,file_bytes=len(raw),link_vaddr=0x1000,
                         source_sha256=hashlib.sha256(raw).hexdigest(),permissions=permissions)
            verifier.verify_segment_snapshots(run,raw,[segment],writes)

    def test_rx_bit_flip_is_rejected_without_guest_write(self):
        with self.assertRaises(AssertionError):self.check_snapshot('R-X',b'Original',[])

    def test_rx_modification_is_rejected_even_with_matching_recorded_write(self):
        with self.assertRaises(AssertionError):self.check_snapshot('R-X',b'Original',[(0x1000,b'O')])

    def test_rw_change_requires_verified_write(self):
        with self.assertRaises(AssertionError):self.check_snapshot('RW-',b'Original',[])
        self.check_snapshot('RW-',b'Original',[(0x1000,b'O')])

    def test_unmodified_rx_snapshot_passes(self):
        self.check_snapshot('R-X',b'original',[])


if __name__=='__main__':unittest.main()
