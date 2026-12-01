"""Independent small-code fixtures for conservative inventory data flow."""
import unittest

from ps5lab.msr_inventory import (Flow, Value, REGS, join, scan_executable,
                                 msr_record)


def fixture(code, writable=False):
    data=bytes.fromhex(code)
    loads=[dict(vaddr=0x1000,offset=0,filesz=len(data),flags=7 if writable else 5)]
    return Flow(data,loads),data,loads


class MsrInventoryTests(unittest.TestCase):
    def accesses(self,code,initial=None):
        f,d,_=fixture(code)
        result=f.analyze(0x1000,0x1000+len(d),initial)
        return [msr_record(i,result['states'][a]) for a,i in sorted(result['instructions'].items())
                if i.mnemonic in ('rdmsr','wrmsr')]

    def test_nonadjacent_argument_register_arithmetic(self):
        # edi=0xc0000100; ecx=edi; ecx+=15; unrelated ebx write.
        r=self.accesses('bf000100c0 89f9 83c10f bb78563412 0f32 c3')[0]
        self.assertEqual(r['index']['constants'],[0xc000010f])

    def test_explicit_sony_value_one_is_not_reinterpreted(self):
        r=self.accesses('b801000000 31d2 b90f0100c0 0f30 c3')[0]
        self.assertEqual(r['write_value']['constants'],[1])
        self.assertEqual(r['index']['constants'],[0xc000010f])

    def test_full_rcx_is_truncated_for_msr_index(self):
        r=self.accesses('48b9100100c012345678 0f32 c3')[0]
        self.assertEqual(r['index']['constants'],[0xc0000110])

    def test_unknown_helper_argument_stays_unknown(self):
        r=self.accesses('89f9 0f32 c3')[0]
        self.assertIsNone(r['index']['constants'])
        self.assertIn('entry:rdi',r['index']['sources'])

    def test_caller_argument_can_instantiate_helper(self):
        initial={r:Value.unknown('arg:'+r) for r in REGS}
        initial['rdi']=Value.const(0x1dd)
        r=self.accesses('89f9 0f32 c3',initial)[0]
        self.assertEqual(r['index']['constants'],[0x1dd])

    def test_conditional_paths_join_possible_indices(self):
        r=self.accesses('85ff 7407 b9dd010000 eb05 b9de010000 0f32 c3')[0]
        self.assertEqual(r['index']['constants'],[0x1dd,0x1de])

    def test_call_kills_volatile_register(self):
        r=self.accesses('b90f0100c0 e800000000 0f32 c3')[0]
        self.assertIsNone(r['index']['constants'])
        self.assertTrue(any('call-clobber' in s for s in r['index']['sources']))

    def test_partial_write_does_not_invent_unknown_high_bits(self):
        r=self.accesses('b10f 0f32 c3')[0]
        self.assertIsNone(r['index']['constants'])

    def test_readonly_table_value_and_writable_initializer_distinguished(self):
        # mov ecx,[rip+3]; rdmsr; ret; dd c0000110.
        code='8b0d03000000 0f32 c3 100100c0'
        for writable in (False,True):
            f,d,_=fixture(code,writable)
            result=f.analyze(0x1000,0x1000+len(d))
            r=msr_record(result['instructions'][0x1006],result['states'][0x1006])
            self.assertEqual(r['index']['constants'],None if writable else [0xc0000110])

    def test_raw_opcode_in_immediate_not_counted_as_access(self):
        f,d,loads=fixture('b80f320000 b9dd010000 0f32 c3')
        scan=scan_executable(d,loads)
        self.assertEqual(len(scan['raw']),2)
        self.assertEqual(list(scan['sites']),[0x100a])
        self.assertIn('inside-other',scan['raw'][0x1001]['classification'])

    def test_relocated_readonly_value_not_treated_as_constant(self):
        f,d,loads=fixture('8b0d03000000 0f32 c3 100100c0')
        f=Flow(d,loads,relocated_addresses=[0x1009])
        result=f.analyze(0x1000,0x1000+len(d))
        self.assertIsNone(result['states'][0x1006]['rcx'].constants)

    def test_32bit_shift_uses_five_count_bits(self):
        r=self.accesses('b901000000 c1e120 0f32 c3')[0]
        self.assertEqual(r['index']['constants'],[1])

    def test_hardware_output_not_assigned_reset_zero(self):
        r=self.accesses('b9100100c0 0f32 89c1 0f32 c3')
        self.assertIsNone(r[1]['index']['constants'])
        self.assertIsNone(r[0]['write_value'])

    def test_loop_widens_and_terminates(self):
        f,d,_=fixture('31c9 ffc1 85ff 75fa 0f32 c3')
        result=f.analyze(0x1000,0x1000+len(d),max_updates=2000)
        self.assertLess(result['updates'],2000)
        self.assertIsNone(result['states'][0x1008]['rcx'].constants)

    def test_unknown_dominates_constant_at_join(self):
        self.assertIsNone(join(Value.const(0x1dd),Value.unknown('external')).constants)


if __name__=='__main__':
    unittest.main()
