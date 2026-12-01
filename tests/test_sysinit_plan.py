import copy
import struct
import unittest
from ps5lab.sysinit_plan import descriptor_membership,initial_plan,dispatcher_cursor_globals
from ps5lab.sysinit_oracle import evaluate


def descriptor(n,address=0x1000,subsystem=2,order=0,**extra):
    r=dict(ordinal=n,descriptor=address,subsystem=subsystem,order=order,primary=0x9000+n,
        primary_argument=n,alternate=0xa000+n,alternate_argument=n+10,callback_valid=True)
    r.update(extra);return r


class SysinitPlanTests(unittest.TestCase):
    ranges={3:[(0x1000,0x1100)]}

    def test_cursor_addresses_are_decoded_from_original_operand_fixtures(self):
        from capstone import Cs,CS_ARCH_X86,CS_MODE_64
        md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
        fixtures={0xffffffff8074c07d:'4c8b2d1c806f03',0xffffffff8074c089:'488b0508806f03',
                  0xffffffff8074c1ac:'4c8b2dd57e6f03',0xffffffff8074c1dc:'488b05ad7e6f03'}
        actual,evidence=dispatcher_cursor_globals(lambda at:next(md.disasm(bytes.fromhex(fixtures[at]),at,count=1)))
        self.assertEqual(list(actual.values()),[0xffffffff83e440a0,0xffffffff83e44098,0xffffffff83e44088,0xffffffff83e44090])
        self.assertEqual(len(evidence),4)

    def test_unresolved_register_cursor_source_is_rejected(self):
        from capstone import Cs,CS_ARCH_X86,CS_MODE_64
        md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
        with self.assertRaises(ValueError):dispatcher_cursor_globals(lambda at:next(md.disasm(bytes.fromhex('488b00'),at,count=1)))

    def test_full_extent_not_just_pointer_start(self):
        self.assertTrue(descriptor_membership(0x10d8,40,3,self.ranges))
        self.assertFalse(descriptor_membership(0x10d9,40,3,self.ranges))
        self.assertFalse(descriptor_membership(0xfff,40,3,self.ranges))

    def test_unknown_ranges_and_selector_are_not_false(self):
        for selector,ranges in ((None,self.ranges),(3,{}),(3,{3:[(None,0x1100)]})):
            self.assertIsNone(descriptor_membership(0x1000,40,selector,ranges))
        self.assertFalse(descriptor_membership(0x1000,40,0,self.ranges))

    def test_known_later_range_match_resolves_unknown_earlier_range(self):
        self.assertTrue(descriptor_membership(0x1000,40,3,{3:[(None,None),(0x1000,0x1100)]}))

    def test_native_wrapping_check_is_not_allocation_approval(self):
        address=(1<<64)-16
        self.assertTrue(descriptor_membership(address,40,3,{3:[(0x1000,0x1100)]}))
        with self.assertRaises(ValueError):initial_plan([descriptor(0,address)],3,self.ranges)

    def test_filter_precedes_unstable_sort_and_changes_ties(self):
        rows=[descriptor(0,0x1000,3),descriptor(1,0x1040,3),descriptor(2,0x2000,0)]
        plan=initial_plan(rows,3,self.ranges)
        self.assertEqual([r['ordinal'] for r in plan['callbacks']],[0,1]);self.assertEqual(plan['rejected_ordinals'],[2])

    def test_primary_alternate_argument_and_completion_order(self):
        rows=[descriptor(0,primary=0),descriptor(1,0x1040,1)]
        plan=initial_plan(rows,3,self.ranges)
        self.assertEqual((plan['callbacks'][0]['function'],plan['callbacks'][0]['argument']),(0xa000,10))
        self.assertTrue(plan['completion_write']['only_after_callback_returns']);self.assertEqual(plan['original_callbacks_executed'],0)

    def test_incomplete_input_prevents_fake_schedule(self):
        plan=initial_plan([descriptor(0)],None,{})
        self.assertFalse(plan['complete']);self.assertIsNone(plan['callbacks'])

    def test_invalid_active_callback_and_duplicate_ordinal_rejected(self):
        for rows in ([descriptor(0,callback_valid=False)],[descriptor(0),descriptor(0)]):
            with self.assertRaises(ValueError):initial_plan(rows,3,self.ranges)

    def test_plan_does_not_mark_original_input_completed(self):
        rows=[descriptor(0)];saved=copy.deepcopy(rows);initial_plan(rows,3,self.ranges)
        self.assertEqual(rows,saved);self.assertEqual(rows[0]['subsystem'],2)


class PredicateOracleTests(unittest.TestCase):
    def reader(self,code=None):
        # Own synthetic predicate: selector == 3 AND [RSI, RSI+RDX] in 1000..1100.
        raw=bytearray.fromhex('554889e58b050000000083f803751d488d0c164881fe0010000072104881f9001100007707b8010000005dc331c05dc3')
        struct.pack_into('<i',raw,6,0x5000-(0x4000+10))
        if code is not None:raw=bytearray(code)
        raw+=bytes(16)
        def read(address,size):
            if address==0x5000 and size==4:return struct.pack('<I',3)
            if 0x4000<=address and address+size<=0x4000+len(raw):return bytes(raw[address-0x4000:address-0x4000+size])
            raise ValueError('Outside own oracle fixture')
        return read

    def test_original_branch_oracle_agrees_on_own_boundary_fixture(self):
        for address,expected in ((0xfff,0),(0x1000,1),(0x10d8,1),(0x10d9,0)):
            with self.subTest(address=address):
                r=evaluate(self.reader(),0x4000,address,40)
                self.assertEqual(r['value'],expected);self.assertFalse(r['native_execution'])

    def test_unknown_instruction_or_missing_register_stops(self):
        for code in (bytes.fromhex('0f32'),bytes.fromhex('4889d8c3')):
            with self.subTest(code=code),self.assertRaises(ValueError):evaluate(self.reader(code),0x4000,0x1000,40)

    def test_instruction_budget_stops_loop(self):
        with self.assertRaises(ValueError):evaluate(self.reader(bytes.fromhex('ebfe')),0x4000,0x1000,40,budget=10)

    def test_oracle_forbids_memory_writes(self):
        with self.assertRaises(ValueError):evaluate(self.reader(bytes.fromhex('b80010000048c70001000000c3')),0x4000,0x1000,40)

    def test_oracle_rejects_invalid_coordinates(self):
        with self.assertRaises(ValueError):evaluate(self.reader(),0x4000,-1,40)
