"""16-bit division preserves upper registers and refuses architectural #DE."""
import unittest
from ps5lab.x86_effects import predict,verify,Dependency,ARITH
from test_globe_handoff import decode,state


class NativeDiv16Tests(unittest.TestCase):
    def test_original_memory_form_preserves_upper_registers(self):
        i=decode('6641f77648',0xffffffff8067a392)
        before=state(rip=i.address,rax=0xfedcba9876540004,rdx=0x123456789abc0000,
                     r14=0x60000-0x48,eflags=0x8d7)
        seen=[]
        def read(at,n):
            seen.append((at,n));return b'\x03\x00'
        effect=predict(i,before,read);after=effect['after']
        self.assertEqual(seen,[(0x60000,2)])
        self.assertEqual((after['rax'],after['rdx']),(0xfedcba9876540001,0x123456789abc0001))
        self.assertEqual(effect['flags_mask'],~ARITH)
        verify(i,before,dict(after,eflags=after['eflags']^ARITH),read,[])
        with self.assertRaises(ValueError):verify(i,before,dict(after,rax=1),read,[])

    def test_signed_truncation_remainder_and_overflow(self):
        i=decode('66f7f9')
        for dividend,divisor,q,r in ((-7,3,-2,-1),(7,-3,-2,1),(-7,-3,2,-1),(-32768,1,-32768,0)):
            before=state(rax=0x1122334455660000|(dividend&0xffff),
                         rdx=0xaabbccddeeff0000|((dividend>>16)&0xffff),rcx=divisor&0xffff)
            effect=predict(i,before,lambda a,n:None)['after']
            self.assertEqual((effect['rax']&0xffff,effect['rdx']&0xffff),(q&0xffff,r&0xffff))
            self.assertEqual(effect['rax']>>16,before['rax']>>16)
            self.assertEqual(effect['rdx']>>16,before['rdx']>>16)
        with self.assertRaisesRegex(Dependency,'division-overflow'):
            predict(i,state(rax=0x8000,rdx=0xffff,rcx=0xffff),lambda a,n:None)

    def test_zero_and_unsigned_overflow_are_stopped_before_execution(self):
        i=decode('66f7f1')
        for registers,reason in ((dict(rcx=0),'division-by-zero'),
                                 (dict(rax=0,rdx=1,rcx=1),'division-overflow')):
            before=state(**registers);saved=dict(before)
            with self.assertRaisesRegex(Dependency,reason):predict(i,before,lambda a,n:None)
            self.assertEqual(before,saved)
