"""UMA bitmap selection has exact PDEP and nonzero BSF semantics."""
import unittest
from ps5lab.x86_effects import predict,verify,Dependency,ARITH
from test_globe_handoff import decode,state


class NativeBitSelectTests(unittest.TestCase):
    def test_native_pdep_sparse_mask_preserves_all_flags(self):
        i=decode('c4e2fbf5c2')
        for source,mask,expected in ((0x10,0xffffffffffffffff,0x10),(3,0x8000000000000001,0x8000000000000001),
                                     (0xffff,0,0),(0x8000,0x55555555,0x40000000)):
            before=state(rax=source,rdx=mask,eflags=0xed7)
            effect=predict(i,before,lambda a,n:None)
            self.assertEqual(effect['after']['rax'],expected)
            self.assertEqual(effect['after']['eflags'],before['eflags'])
            self.assertEqual(effect['flags_mask'],-1)

    def test_pdep_32bit_clears_upper_destination(self):
        i=decode('c4e27bf5c2')
        before=state(rax=0xfedcba9800000003,rdx=0x10000000a,eflags=0xed7)
        self.assertEqual(predict(i,before,lambda a,n:None)['after']['rax'],0xa)

    def test_nonzero_bsf_checks_zf_and_defined_destination(self):
        i=decode('480fbc45e8')
        before=state(rbp=0x80000,rax=0xfedcba987654ffff,eflags=0xed7)
        def read(at,n):
            self.assertEqual((at,n),(0x80000-0x18,8));return (1<<63).to_bytes(8,'little')
        effect=predict(i,before,read);self.assertEqual(effect['after']['rax'],63)
        self.assertEqual(effect['after']['eflags']&0x40,0)
        self.assertEqual(effect['flags_mask'],~(ARITH&~0x40))
        verify(i,before,dict(effect['after'],eflags=effect['after']['eflags']^(ARITH&~0x40)),read,[])
        with self.assertRaises(ValueError):verify(i,before,dict(effect['after'],eflags=effect['after']['eflags']|0x40),read,[])

    def test_zero_bsf_is_not_given_a_fabricated_destination(self):
        with self.assertRaisesRegex(Dependency,'undefined-bsf-zero-destination'):
            predict(decode('480fbcc1'),state(rcx=0),lambda a,n:None)
