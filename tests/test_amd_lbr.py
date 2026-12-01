import json
from pathlib import Path
import unittest

from ps5lab.harness import ROOT
from ps5lab.lbr_probe import check_history
from ps5lab.globe_handoff_probe import decoder
from ps5lab.x86_effects import predict,Dependency


class LegacyLbrTests(unittest.TestCase):
    def instruction(self,code):return next(decoder().disasm(bytes.fromhex(code),0x1000))
    def state(self,msr):return dict(rip=0x1000,rcx=msr,rax=7,rdx=8,eflags=2)

    def test_unknown_or_unmeasured_msr_remains_dependency(self):
        for msr in (0x1dd,0xc0000110,0xc000010f):
            with self.assertRaises(Dependency):predict(self.instruction('0f32'),self.state(msr),None,system_state={})
        with self.assertRaises(Dependency):
            predict(self.instruction('0f32'),self.state(0xc0000110),None,system_state={'_legacy_lbr':{0xc0000110:0}})

    def test_msr_checker_uses_explicit_full_width_observation(self):
        value=0xfedcba9876543210
        result=predict(self.instruction('0f32'),self.state(0x1dd),None,system_state={'_legacy_lbr':{0x1dd:value}})['after']
        self.assertEqual((result['rax'],result['rdx']),(0x76543210,0xfedcba98))
        self.assertEqual((result['rcx'],result['eflags'],result['rip']),(0x1dd,2,0x1002))
        with self.assertRaises(Dependency):
            predict(self.instruction('0f30'),self.state(0x1dd),None,system_state={'_legacy_lbr':{0x1dd:0}})

    def test_raw_live_history_rejects_wrong_branch_event_and_shared_cpu_values(self):
        # The runtime guest's independently labelled addresses are the oracle;
        # toggling an event's origin must fail even if a JSON pass flag remains.
        path=ROOT/'evidence/globe700-lbr/history-suite-v6.json'
        r=json.loads(path.read_text())
        archived=ROOT/'evidence/globe700-lbr/run-archives'/Path(r['source_run']).name/'mailbox.bin'
        raw=(archived if archived.exists() else Path(r['source_run'])/'mailbox.bin').read_bytes()
        self.assertTrue(check_history(raw,r['labels'])['passed'])
        for index,field in ((3,1),(10,3),(11,1),(14,0),(18,1),(19,2)):
            bad=bytearray(raw);bad[0x100+index*40+field*8]^=1
            self.assertFalse(check_history(bytes(bad),r['labels'])['passed'])


if __name__=='__main__':unittest.main()
