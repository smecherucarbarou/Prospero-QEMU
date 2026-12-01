import copy
import json
from pathlib import Path
import struct
import unittest
from ps5lab.debugextn import CASES,cpuid_contract,decode_mailbox,validate_mailbox,interrupt_gate,validate_gp_frame

ROOT=Path(__file__).resolve().parents[1]


class DebugExtensionContractTests(unittest.TestCase):
    def profile(self):return json.loads((ROOT/'evidence/globe700-preload/cpuid-hypervisor-profile.json').read_text())

    def test_out_of_range_cpuid_bits_do_not_advertise_lbr(self):
        profile=self.profile();contract=cpuid_contract(profile)
        self.assertEqual(contract['max_extended'],0x8000001e)
        self.assertEqual((contract['family'],contract['model'],contract['stepping']),(0x17,1,2))
        self.assertTrue(contract['raw_out_of_range_80000022']['eax']&2)
        self.assertFalse(contract['architectural_lbr_stack'])
        self.assertEqual(contract['documented_architectural_reserved_mask']&1,1)
        self.assertFalse(contract['debugextn_value_one_has_public_semantics'])

    def test_feature_requires_valid_leaf_and_required_measurement(self):
        profile=self.profile()
        for row in profile['rows']:
            if row['leaf']==0x80000000:row['eax']=0x80000022
        self.assertTrue(cpuid_contract(profile)['architectural_lbr_stack'])
        profile['rows']=[r for r in profile['rows'] if r['leaf']!=0x80000022]
        with self.assertRaises(ValueError):cpuid_contract(profile)
        profile=self.profile();profile['rows'].append(profile['rows'][0])
        with self.assertRaises(ValueError):cpuid_contract(profile)

    def test_native_gate_rejects_wrong_type_selector_ist_reserved_and_extent(self):
        raw=struct.pack('<HHBBHII',0x67a0,0x20,0,0x8e,0x804b,0xffffffff,0)
        self.assertEqual(interrupt_gate(raw,13,4095)['target'],0xffffffff804b67a0)
        for offset,value in ((2,8),(4,1),(5,0x8f),(12,1)):
            bad=bytearray(raw);bad[offset]=value
            with self.assertRaises(ValueError):interrupt_gate(bytes(bad),13,4095)
        with self.assertRaises(ValueError):interrupt_gate(raw,13,207)

    def test_gp_frame_requires_origin_saved_rf_alignment_and_unchanged_registers(self):
        before=dict(rip=0xffffffff80a19e0f,rsp=0xffffffff83630fb8,cs=0x20,ss=0x28,eflags=0x46,rax=1,rcx=0xc000010f,gs_base=0xffffffff84480b80)
        gate=dict(target=0xffffffff804b67a0)
        after=dict(before,rip=gate['target'],rsp=0xffffffff83630f80)
        raw=struct.pack('<6Q',0,before['rip'],0x20,0x10046,before['rsp'],0x28)
        self.assertFalse(validate_gp_frame(before,after,raw,gate)['instruction_retired'])
        for at in (0,8,16,24,32,40):
            bad=bytearray(raw);bad[at]^=1
            with self.assertRaises(ValueError):validate_gp_frame(before,after,bytes(bad),gate)
        for name in ('rax','gs_base','rsp','rip','eflags'):
            bad=dict(after);bad[name]^=8
            with self.assertRaises(ValueError):validate_gp_frame(before,bad,raw,gate)

    def test_actual_strict_and_legacy_mailboxes_reject_false_success(self):
        for name,strict in (('EPYC-strict',True),('EPYC-legacy',False)):
            path=ROOT/'evidence/globe700-msr'/name
            report=json.loads((path/'report.json').read_text());raw=(path/'mailbox.bin').read_bytes()
            rows=decode_mailbox(raw)
            self.assertTrue(validate_mailbox(rows,strict,report['own_read_rip'],report['own_write_rip']))
            self.assertEqual(len(rows),len(CASES))
            rows[2]['gp_count']=1-rows[2]['gp_count']
            with self.assertRaises(ValueError):validate_mailbox(rows,strict,report['own_read_rip'],report['own_write_rip'])
            for bad in (raw[:-1],b'BADMAGIC'+raw[8:],raw[:12]+bytes(4)+raw[16:]):
                with self.assertRaises(ValueError):decode_mailbox(bad)


if __name__=='__main__':unittest.main()
