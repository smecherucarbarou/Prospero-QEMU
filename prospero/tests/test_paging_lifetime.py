# SPDX-License-Identifier: MIT
"""Full-system TCG architectural checks; RTLD's intermittent EFAULT stays open."""
import os
import tempfile
import unittest
from pathlib import Path
from prospero.tests.test_platform import Guest, build_guest


@unittest.skipUnless(os.environ.get('PROSPERO_QEMU'), 'set PROSPERO_QEMU')
class PagingLifetimeTests(unittest.TestCase):
    def test_demand_fault_write_protection_and_tlb_page_reuse(self):
        with tempfile.TemporaryDirectory(prefix='prospero-paging-') as td:
            tmp = Path(td)
            binary = build_guest(tmp, 'paging_lifetime.S')
            log = tmp / 'paging.log'
            guest = Guest(['-M', 'prospero', '-m', '256M', '-kernel', str(binary),
                '-chardev', 'file,id=dbg,path=%s' % log,
                '-device', 'isa-debugcon,chardev=dbg,iobase=0xe9'], tmp)
            try:
                status = guest.run_until_stopped(timeout=15)
                self.assertEqual(log.read_bytes(), b'MDWT')
                self.assertEqual(status, 'paused')
            finally:
                guest.close()
