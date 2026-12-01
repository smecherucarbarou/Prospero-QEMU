import json
import struct
import unittest
from ps5lab.globe_handler_probe import baseline,preflight,validate_partial_frame,FIRST_READ
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict,Dependency
from ps5lab.debugextn import HANDLER_CASES,decode_mailbox,validate_mailbox,validate_gp_frame
from ps5lab.harness import ROOT


class NativeHandlerTests(unittest.TestCase):
    def test_original_prologue_preserves_input_and_stops_at_first_diagnostic_read(self):
        report,memory,system=baseline();first=report['native_msr_fault'];state=dict(first['after']);md=decoder()
        expected=[0xffffffff804b67a0,0xffffffff80451fb0,0xffffffff80451fb7,0xffffffff80451fbf,
                  0xffffffff80451fcb,0xffffffff80451fd0,0xffffffff80451fd5,0xffffffff80451fda]
        for rip in expected:
            self.assertEqual(state['rip'],rip);i=instruction(md,memory.loads,memory.data,rip)
            result=predict(i,state,memory.read,system_state=system)
            for w in result['writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
            state=result['after']
        self.assertEqual(state['rip'],FIRST_READ);self.assertEqual(state['rcx'],0x1dd)
        self.assertEqual(state['rsp'],first['after']['rsp']-0xe0)
        raw=memory.read(state['rsp'],0x110);decoded=validate_partial_frame(first,raw)
        self.assertFalse(decoded['full_software_frame_initialized'])
        self.assertEqual(decoded['saved_fault_rip_unchanged'],0xffffffff80a19e0f)
        with self.assertRaises(Dependency):predict(instruction(md,memory.loads,memory.data,state['rip']),state,memory.read,system_state=system)
        for offset in (0x10,0x18,0x30,0x78,0x80,0xe0,0xe8,0xf8):
            bad=bytearray(raw);bad[offset]^=1
            with self.assertRaises(ValueError):validate_partial_frame(first,bytes(bad))

    def test_nested_gp_frame_has_different_origin_and_preserves_original_frame(self):
        report,_,_=baseline();first=report['native_msr_fault'];before=dict(first['after'],rip=FIRST_READ,rcx=0x1dd,rsp=first['after']['rsp']-0xe0,eflags=0x86)
        after=dict(before,rip=first['gate']['target'],rsp=(before['rsp']&~15)-48)
        raw=struct.pack('<6Q',0,FIRST_READ,before['cs'],before['eflags']|0x10000,before['rsp'],before['ss'])
        verified=validate_gp_frame(before,after,raw,first['gate'])
        self.assertEqual(verified['fault_rip'],FIRST_READ)
        self.assertFalse(verified['instruction_retired'])
        self.assertNotEqual(after['rsp'],first['frame_address'])

    def test_diagnostic_probes_are_distinct_from_previous_msr_cases(self):
        for name,strict in (('EPYC-strict',True),('EPYC-legacy',False)):
            path=ROOT/'evidence/globe700-handler/diagnostics'/name
            r=json.loads((path/'report.json').read_text());raw=(path/'mailbox.bin').read_bytes()
            rows=decode_mailbox(raw,HANDLER_CASES)
            self.assertTrue(validate_mailbox(rows,strict,r['own_read_rip'],r['own_write_rip'],HANDLER_CASES))
            self.assertEqual(rows[0]['msr'],0x1dd);self.assertEqual(rows[0]['gp_count'],int(strict))
            with self.assertRaises(ValueError):validate_mailbox(rows,strict,r['own_read_rip'],r['own_write_rip'])

    def test_preflight_is_bounded_and_not_execution_evidence(self):
        trace,stop=preflight()
        self.assertEqual(len(trace),8);self.assertEqual(stop['rip'],FIRST_READ)
        self.assertEqual(stop['msr'],0x1dd)
        self.assertTrue(all(s['mnemonic']!='iretq' for s in trace))


if __name__=='__main__':unittest.main()
