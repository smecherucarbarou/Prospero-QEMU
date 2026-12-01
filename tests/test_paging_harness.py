import unittest

from ps5lab.paging_harness import PAGE, PagingLayout, diagnose


ROOT = 0x200000
STATE = dict(cr0=0x80010033, cr3=ROOT, cr4=0x20, efer=0xd00)
HIGH = 0xffff800000000000


class PagingHarnessTests(unittest.TestCase):
    def setUp(self):
        self.layout = PagingLayout([(ROOT, 0x80000000)], ROOT, 16 * PAGE)

    def inspect(self, address, size=1, **kw):
        return diagnose([(ROOT, bytes(self.layout.tables))], STATE, 40, address, size, **kw)

    def test_large_leaves_use_the_correct_level_and_offset(self):
        for size, va, pa, entry_count in ((1 << 21, HIGH, 0x800000, 3),
                                         (1 << 30, HIGH + (1 << 30), 0x40000000, 2)):
            name = str(size)
            self.layout.reserve(name, pa, size)
            self.layout.map(va, name, size=size, user=True, executable=True)
            leaf = self.inspect(va + size - 1, access='execute', cpl=3)['parts'][0]['walk']
            self.assertEqual((leaf['page_size'], leaf['physical_address'], len(leaf['steps'])),
                             (size, pa + size - 1, entry_count))
            self.assertTrue(leaf['access_allowed'])

    def test_cross_page_read_and_second_page_write_protection(self):
        self.layout.reserve('left', 0x400000, PAGE)
        self.layout.reserve('right', 0x700000, PAGE)
        self.layout.map(HIGH, 'left', writable=True)
        self.layout.map(HIGH + PAGE, 'right')
        result = self.inspect(HIGH + PAGE - 4, 8)
        self.assertTrue(result['allowed'])
        self.assertEqual([(x['bytes'], x['walk']['physical_address']) for x in result['parts']],
                         [(4, 0x400ffc), (4, 0x700000)])
        fault = self.inspect(HIGH + PAGE - 4, 8, access='write')['parts'][-1]['walk']
        self.assertEqual((fault['virtual_address'], fault['exception'], fault['error_code']),
                         (HIGH + PAGE, 14, 3))

    def test_nx_and_user_permissions_refuse_different_accesses(self):
        self.layout.reserve('data', 0x400000, PAGE)
        self.layout.map(HIGH, 'data')
        for context, code in ((dict(access='execute'), 17), (dict(cpl=3), 5)):
            leaf = self.inspect(HIGH, **context)['parts'][0]['walk']
            self.assertEqual((leaf['status'], leaf['error_code']), ('protection', code))

    def test_refuses_ram_holes_overlaps_and_excess_initialization(self):
        self.layout.reserve('data', 0x400000, 2 * PAGE, b'abcd')
        for start, size, data in ((ROOT, PAGE, b''), (0x401000, PAGE, b''),
                                  (0x80000000, PAGE, b''), (0x600000, PAGE, bytes(PAGE + 1))):
            with self.subTest(start=start), self.assertRaises(ValueError):
                self.layout.reserve('invalid', start, size, data)
        self.assertEqual(self.layout.payloads, {'data': b'abcd'})
        self.assertEqual(set(self.layout.allocations), {'tables', 'data'})

    def test_refuses_virtual_and_physical_mapping_overlap(self):
        self.layout.reserve('huge', 0x400000, 1 << 21)
        self.layout.reserve('other', 0x700000, PAGE)
        self.layout.map(HIGH, 'huge', size=1 << 21)
        before = self.layout.tables[:]
        for va, name in ((HIGH + PAGE, 'other'), (HIGH + (1 << 21), 'huge'), (1 << 47, 'other')):
            with self.subTest(va=va), self.assertRaises(ValueError):
                self.layout.map(va, name)
        self.assertEqual(self.layout.tables, before)

    def test_out_of_table_pages_does_not_commit_partial_hierarchy(self):
        layout = PagingLayout([(ROOT, 0x800000)], ROOT, 2 * PAGE)
        layout.reserve('data', 0x400000, PAGE)
        with self.assertRaisesRegex(ValueError, 'arena exhausted'):
            layout.map(HIGH, 'data')
        self.assertEqual(layout.tables, bytearray(2 * PAGE))
        self.assertEqual(layout.next_table, PAGE)
        self.assertEqual(layout.mappings, [])

    def test_snapshot_distinguishes_missing_bytes_and_noncanonical_address(self):
        leaf = self.inspect(1 << 47)['parts'][0]['walk']
        self.assertEqual((leaf['status'], leaf['exception']), ('noncanonical', 13))
        result = diagnose([(ROOT, b'\0' * 8)], STATE, 40, HIGH, 1)
        leaf = result['parts'][0]['walk']
        self.assertEqual(leaf['status'], 'capture_missing')
        self.assertNotIn('exception', leaf)


if __name__ == '__main__':
    unittest.main()
