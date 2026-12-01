"""Synthetic opt-in and generic instruction verifier regressions, no Sony run."""
import copy
import struct
import unittest
from test_globe_handoff import decode,state
from ps5lab.x86_effects import predict,Dependency
from ps5lab.sony_msr_probe import check,BSP,AP


def context():return dict(_sony_msr_experiment=True,_sony_shadow={n:0 for n in range(0xc000010f,0xc0000118)})


class SonyExperimentTests(unittest.TestCase):
    def test_default_and_false_never_enable_private_oracle(self):
        for c in (None,{},dict(_sony_msr_experiment=False)):
            with self.assertRaisesRegex(Dependency,'unmodeled-msr'):
                predict(decode('0f30'),state(rcx=0xc000010f,rax=1),lambda a,n:b'',system_state=c)

    def test_control_one_has_explicit_effect_without_mutating_oracle(self):
        c=context();old=copy.deepcopy(c)
        effect=predict(decode('0f30'),state(rcx=0xc000010f,rax=1),lambda a,n:b'',system_state=c)
        self.assertEqual(c,old)
        self.assertEqual(effect['after']['rip'],0x1002)
        self.assertEqual(effect['system_effects'],[dict(kind='synthetic-sony-msr',msr=0xc000010f,value=1)])
        self.assertEqual(effect['writes'],[])

    def test_control_zero_and_amd_bit_six_are_rejected(self):
        c=context()
        for v in (0,2,0x40,0x41,1<<32,(1<<64)-1):
            with self.subTest(value=v),self.assertRaisesRegex(Dependency,'unsupported-synthetic-control'):
                predict(decode('0f30'),state(rcx=0xc000010f,rax=v&0xffffffff,rdx=v>>32),lambda a,n:b'',system_state=c)
        self.assertEqual(c['_sony_shadow'][0xc000010f],0)

    def test_all_eight_bank_values_roundtrip_without_truncation(self):
        c=context()
        for n in range(8):
            msr=0xc0000110+n;v=0xfedcba9800000000+n
            e=predict(decode('0f30'),state(rcx=msr,rax=v&0xffffffff,rdx=v>>32),lambda a,n:b'',system_state=c)
            self.assertEqual(e['system_effects'][0]['value'],v)
            c['_sony_shadow'][msr]=v
            got=predict(decode('0f32'),state(rcx=msr),lambda a,n:b'',system_state=c)['after']
            self.assertEqual(got['rax']|(got['rdx']<<32),v)

    def test_outside_bank_never_gains_permission(self):
        for msr in (0xc000010e,0xc0000118,0xc0010110):
            with self.assertRaisesRegex(Dependency,'unmodeled-msr'):
                predict(decode('0f32'),state(rcx=msr),lambda a,n:b'',system_state=context())

    def test_private_privilege_guard(self):
        for code in ('0f30','0f32'):
            with self.assertRaisesRegex(Dependency,'privileged-msr'):
                predict(decode(code),state(cs=0x23,rcx=0xc0000110),lambda a,n:b'',system_state=context())

    def test_architectural_msr_reads_require_measured_state(self):
        with self.assertRaisesRegex(Dependency,'unmeasured-architectural'):
            predict(decode('0f32'),state(rcx=0xc0000082),lambda a,n:b'',system_state={})
        e=predict(decode('0f30'),state(rcx=0x174,rax=0x12345678),lambda a,n:b'',system_state={})
        self.assertEqual(e['system_effects'][0]['value'],0x5678)

    def test_ltr_checks_descriptor_and_sets_only_busy_bit(self):
        raw=struct.pack('<QQ',0x0000890670000067,0)
        ctx=dict(gdt_base=0x8000,gdt_limit=0x100)
        e=predict(decode('0f00d8'),state(rax=0x28),lambda at,n:raw,system_state=ctx)
        self.assertEqual(e['system_effects'],[dict(kind='tr',selector=0x28,base=0x67000,limit=103)])
        self.assertEqual(e['writes'],[dict(address=0x8028,bytes_hex=struct.pack('<Q',0x00008b0670000067).hex())])
        for val in (0x00008b0670000067,0x0000090670000067):
            with self.assertRaises(Dependency):
                predict(decode('0f00d8'),state(rax=0x28),lambda at,n:struct.pack('<QQ',val,0),system_state=ctx)

    def test_ltr_rejects_invalid_selector_privilege_and_bound(self):
        for s,c in ((state(rax=0),dict(gdt_base=0,gdt_limit=100)),
                    (state(rax=0x2c),dict(gdt_base=0,gdt_limit=100)),
                    (state(rax=0x28,cs=3),dict(gdt_base=0,gdt_limit=100)),
                    (state(rax=0x28),dict(gdt_base=0,gdt_limit=46))):
            with self.assertRaises(Dependency):predict(decode('0f00d8'),s,lambda a,n:bytes(n),system_state=c)

    def test_ror_preserves_zf_and_masks_undefined_overflow(self):
        e=predict(decode('48c1c903'),state(rcx=0x11,eflags=0x42),lambda a,n:b'')
        self.assertEqual(e['after']['rcx'],0x2000000000000002)
        self.assertEqual(e['after']['eflags']&0x40,0x40)
        self.assertFalse(e['flags_mask']&0x800)
        one=predict(decode('48d1c8'),state(rax=1),lambda a,n:b'')['after']
        self.assertEqual(one['rax'],1<<63)
        self.assertEqual(one['eflags']&0x801,0x801)

    def test_bt_wraps_register_index_and_preserves_zf(self):
        e=predict(decode('0fa3c1'),state(rcx=0x80,rax=39,eflags=0x42),lambda a,n:b'')
        self.assertEqual(e['after']['eflags']&0x41,0x41)
        self.assertFalse(e['flags_mask']&0x894)
        with self.assertRaisesRegex(Dependency,'memory-bit-string'):
            predict(decode('0fa301'),state(),lambda a,n:bytes(n))

    def test_runtime_mailbox_oracle_detects_cross_cpu_alias(self):
        raw=bytearray(0x500)
        for offset,values in ((0x100,[0]*9),(0x180,BSP),(0x200,BSP),(0x280,[0]*9),(0x300,AP),(0x380,BSP)):
            struct.pack_into('<9Q',raw,offset,*values)
        struct.pack_into('<I',raw,12,19);struct.pack_into('<I',raw,0x28,3);struct.pack_into('<I',raw,0x2c,1)
        self.assertTrue(check(raw)['passed'])
        struct.pack_into('<9Q',raw,0x380,*AP)
        self.assertFalse(check(raw)['passed'])

if __name__=='__main__':unittest.main()
