"""Default-off observation and independently captured VMMCALL negative controls."""
import copy
import gzip
import inspect
import json
from pathlib import Path
import shutil
import tempfile
import unittest

from ps5lab.globe_handoff_probe import run_once
from ps5lab.vmmcall_observer import cpu_observation
from ps5lab.vmmcall_verify import verify_probe,decode_registers

ROOT=Path(__file__).resolve().parents[1]
EVIDENCE=ROOT/'evidence/vmmcall-lab'
ARCH=EVIDENCE/'architecture-final'


class VmmcallTests(unittest.TestCase):
    def case(self,name):return json.loads((ARCH/name/'report.json').read_text())

    def mutated(self,name,change):
        with tempfile.TemporaryDirectory() as tmp:
            dest=Path(tmp)
            for filename in ('report.json','build.json','gdb-transcript.json.gz','qemu-trace.log'):
                shutil.copy2(ARCH/name/filename,dest/filename)
            r=json.loads((dest/'report.json').read_text());change(r)
            (dest/'report.json').write_text(json.dumps(r))
            with self.assertRaises(AssertionError):verify_probe(dest)

    def test_observation_is_explicitly_default_off(self):
        self.assertIs(inspect.signature(run_once).parameters['observe_vmmcall'].default,False)
        for name in ('native-cr3-kernel-map-lab','native-cr3-kernel-map-continuity-lab','H-native-cr3-observation'):
            self.assertNotIn('observe_vmmcall',json.loads((ROOT/f'configs/pmap-lab/{name}.json').read_text()))

    def test_all_six_independent_guests_replay_from_committed_rsp(self):
        suite=json.loads((ARCH/'suite.json').read_text());self.assertTrue(suite['passed']);self.assertEqual(len(suite['cases']),6)
        for r in suite['cases']:
            with self.subTest(name=r['name']):self.assertTrue(verify_probe(ARCH/r['name'])['passed'])

    def test_current_cpu_ud_has_no_error_code_and_no_retirement(self):
        r=self.case('current');self.assertEqual(len(bytes.fromhex(r['frame_hex'])),40)
        self.assertEqual(r['after']['rip'],r['labels']['ud_handler'])
        self.assertFalse(r['verification']['fault_instruction_retired'])
        self.assertFalse(r['observation']['virtualization']['efer_svme'])

    def test_svme_without_interception_does_not_invent_a_service_return(self):
        r=self.case('svme-enabled');self.assertTrue(r['observation']['virtualization']['efer_svme'])
        self.assertEqual(r['verification']['outcome'],'ud-no-error-code')

    def test_cpuid_svm_disabled_write_is_recorded_as_masked_in_this_qemu(self):
        r=self.case('svme-without-svm');self.assertFalse(r['observation']['virtualization']['cpuid_svm'])
        self.assertTrue(r['configuration']['svme']);self.assertFalse(r['observation']['registers']['efer']&0x1000)

    def test_nested_intercept_exits_with_original_selector_and_rip(self):
        r=self.case('nested-intercept');self.assertEqual(r['verification']['outcome'],'intercept-vmexit81')
        self.assertEqual(r['observation']['registers']['rax'],0x14)
        self.assertFalse(r['verification']['fault_instruction_retired'])

    def test_selector_0e_and_14_are_not_conflated(self):
        self.assertEqual(self.case('selector-0e')['observation']['registers']['rax'],0xe)
        self.assertEqual(self.case('current')['observation']['registers']['rax'],0x14)

    def test_fault_frame_tamper_rejected(self):
        def change(r):r['frame_hex']='00'*8+r['frame_hex'][16:]
        self.mutated('current',change)

    def test_register_and_rflags_tamper_rejected(self):
        for field in ('rax','efer','eflags'):
            with self.subTest(field=field):
                self.mutated('current',lambda r:r['observation']['registers'].__setitem__(field,r['observation']['registers'][field]^1))

    def test_vmexit_code_tamper_rejected(self):
        def change(r):
            raw=bytearray.fromhex(r['vmcb_hex']);raw[0x70]=0x80;r['vmcb_hex']=raw.hex()
        self.mutated('nested-intercept',change)

    def test_read_only_observer_rejects_wrong_instruction_or_moving_cpu(self):
        state=self.case('current')['observation']['registers']
        class Remote:
            def memory(self,a,n):return bytes.fromhex('0f01d9')
            def architectural_registers(self):return dict(state,rip=state['rip']+3)
        with self.assertRaisesRegex(ValueError,'moved'):cpu_observation(Remote(),None,state,origin='test',virtualization={})
        remote=Remote();remote.memory=lambda a,n:bytes(3)
        with self.assertRaisesRegex(ValueError,'bytes differ'):cpu_observation(remote,None,state,origin='test',virtualization={})

    def test_saved_native_observation_stops_without_kernel_or_service_changes(self):
        p=EVIDENCE/'native-final/native-cr3-kernel-map-continuity-lab'
        obs=json.loads((p/'vmmcall-observation.json').read_text());proof=json.loads((p/'independent-verification.json').read_text())
        self.assertTrue(proof['passed']);self.assertTrue(proof['vmmcall_observation']['passed'])
        self.assertEqual(obs['registers']['rax'],0x14);self.assertEqual(obs['registers']['rip'],0xffffffff80dc24df)
        self.assertFalse(obs['instruction_attempted']);self.assertFalse(obs['retired']);self.assertFalse(obs['service_contract_known'])
        self.assertTrue(any(f.get('reliable') for f in obs['frame_chain']))
        self.assertEqual(len(obs['referenced_kernel_memory']),3)
        self.assertEqual(obs['return_path']['original_next_bytes_hex'],'5b5dc3')
        self.assertTrue(obs['argument_memory']['unowned_intervals_not_read'])

    def test_original_strings_support_role_but_not_complete_contract(self):
        r=json.loads((EVIDENCE/'local-contract-audit.json').read_text())
        self.assertEqual(r['confirmed']['selector'],0x14)
        self.assertEqual(r['confirmed']['accepted_ids'],[1,6,9,10])
        self.assertEqual(r['confirmed']['caller_name_from_original_literal'],'psp_mbox_map_tmr')
        self.assertFalse(r['compatibility_service_implemented']);self.assertTrue(r['unknown'])
