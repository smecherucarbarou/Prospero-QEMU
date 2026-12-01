"""POPCNT's fully defined status flags and destination widths."""
import unittest
from ps5lab.x86_effects import predict,ARITH
from test_globe_handoff import decode,state


class NativePopcntTests(unittest.TestCase):
    def test_native_stack_operand_and_all_defined_flags(self):
        i=decode('f3480fb84dc8',0xffffffff8067a3a7)
        before=state(rip=i.address,rbp=0x80000,rcx=0xfedcba9876543210,eflags=0xed7)
        reads=[]
        def read(at,n):
            reads.append((at,n));return b'\xff'*n
        effect=predict(i,before,read)
        self.assertEqual(reads,[(before['rbp']-0x38,8)])
        self.assertEqual(effect['after']['rcx'],64)
        self.assertEqual(effect['after']['eflags'],before['eflags']&~ARITH)
        self.assertEqual(effect['flags_mask'],-1)

    def test_zero_and_destination_widths(self):
        for code,bits,upper in (('66f30fb8c1',16,0xfedcba9876540000),
                                ('f30fb8c1',32,0),('f3480fb8c1',64,0)):
            i=decode(code)
            for source in (0,1,0x8001,(1<<bits)-1):
                before=state(rax=0xfedcba987654ffff,rcx=source,eflags=0xed7)
                effect=predict(i,before,lambda a,n:None)
                self.assertEqual(effect['after']['rax'],upper|source.bit_count())
                self.assertEqual(effect['after']['eflags'],(before['eflags']&~ARITH)|(0x40 if not source else 0))
