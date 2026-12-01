"""HLE isolation, strict admission, raw QEMU replay and synthetic negative controls."""
import copy
import inspect
import json
from pathlib import Path
import shutil
import tempfile
import unittest

from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_handoff_probe import run_once
from ps5lab.harness import sha256
from ps5lab.vmmcall_hle import load_profile,classify,observe_sony,SONY_SITE,SONY_WRAPPER
from ps5lab.vmmcall_hle_verify import verify_capture

ROOT=Path(__file__).resolve().parents[1]
EVIDENCE=ROOT/'evidence/vmmcall-hle-lab'
MATRIX=EVIDENCE/'matrix-final'


class VmmcallHleTests(unittest.TestCase):
    def case(self,name):return json.loads((MATRIX/name/'report.json').read_text())

    def observation(self):return copy.deepcopy(self.case('synthetic-success')['observation'])

    def test_profile_and_existing_runner_default_off(self):
        self.assertFalse(load_profile()['enabled'])
        self.assertIsNone(inspect.signature(run_once).parameters['vmmcall_hle_profile'].default)
        self.assertIsNone(classify(None,None,origin='invalid'))
        self.assertIsNone(classify(load_profile(),None,origin='invalid'))

    def test_opt_in_does_not_modify_profile_file_or_native_profiles(self):
        path=ROOT/'configs/vmmcall-hle-lab.json';before=path.read_bytes()
        self.assertTrue(load_profile(opt_in=True)['enabled']);self.assertEqual(path.read_bytes(),before)
        for name in ('H-native-cr3-observation','native-cr3-kernel-map-continuity-lab'):
            self.assertNotIn('vmmcall_hle',json.loads((ROOT/f'configs/pmap-lab/{name}.json').read_text()))

    def test_non_synthetic_or_globally_enabled_profile_rejected(self):
        for field,value in [('classification','hardware-faithful'),('backend','global-intercept'),('enabled',True)]:
            cfg=load_profile();cfg[field]=value
            with tempfile.TemporaryDirectory() as tmp:
                path=Path(tmp)/'profile.json';path.write_text(json.dumps(cfg))
                with self.assertRaises(ValueError):load_profile(path,opt_in=True)

    def test_call_site_opcode_selector_cpl_and_argument_mismatches_rejected(self):
        cfg=load_profile(opt_in=True);good=self.observation();site=good['instruction']['rip']
        for key,value in [('rip',site+3),('rax',0x15),('rax',0x100000014),('cs',3),('rcx',0x71000),('rdx',0x20000),('rbx',2)]:
            obs=copy.deepcopy(good);obs['registers'][key]=value
            with self.subTest(key=key,value=value),self.assertRaises(ValueError):
                classify(cfg,obs,origin='independent-authored-guest',call_site=site)
        obs=copy.deepcopy(good);obs['instruction']['bytes_hex']='909090'
        with self.assertRaises(ValueError):classify(cfg,obs,origin='independent-authored-guest',call_site=site)

    def test_only_declared_origins_and_responses_admitted(self):
        cfg=load_profile(opt_in=True);obs=self.observation();site=obs['instruction']['rip']
        for origin,response in [('unknown','synthetic-success'),('independent-authored-guest','authorized')]:
            with self.assertRaises(ValueError):classify(cfg,obs,origin=origin,call_site=site,response=response)

    def test_policy_is_pure_and_synthetic_success_does_not_complete_tmr(self):
        cfg=load_profile(opt_in=True);obs=self.observation();before=copy.deepcopy((cfg,obs))
        d=classify(cfg,obs,origin='independent-authored-guest',call_site=obs['instruction']['rip'],response='synthetic-success')
        self.assertEqual((cfg,obs),before);self.assertEqual(d['return_rax'],0)
        self.assertFalse(d['tmr_mapping_completed']);self.assertFalse(d['psp_authorization_created'])
        self.assertEqual(d['native_retirement_credit'],0)

    def test_original_sony_success_and_error_responses_prohibited(self):
        obs=self.observation();obs['instruction']['rip']=SONY_SITE;obs['registers']['rip']=SONY_SITE
        cfg=load_profile(opt_in=True)
        for response in ('synthetic-success','synthetic-error'):
            with self.assertRaisesRegex(ValueError,'prohibited'):classify(cfg,obs,origin='original-Sony-Globe-7.00',response=response)
        d=classify(cfg,obs,origin='original-Sony-Globe-7.00')
        self.assertEqual(d['action'],'retain-real-stop');self.assertIsNone(d['return_rax'])

    def test_native_policy_requires_original_wrapper_evidence(self):
        obs=self.observation();obs['instruction']['rip']=SONY_SITE;obs['registers']['rip']=SONY_SITE
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(ValueError,'calling function'):
                observe_sony(load_profile(opt_in=True),obs,[],Path(tmp))

    def test_all_seven_qemu_captures_pass_offline_rsp_and_physical_verification(self):
        suite=json.loads((MATRIX/'suite.json').read_text());self.assertTrue(suite['passed']);self.assertEqual(len(suite['cases']),7)
        for r in suite['cases']:
            with self.subTest(name=r['name']):self.assertTrue(verify_capture(MATRIX/r['name'])['passed'])

    def test_default_off_preserves_real_ud_and_has_no_synthetic_steps(self):
        r=self.case('default-off');self.assertEqual(r['outcome'],'architectural-ud')
        self.assertIsNone(r['decision']);self.assertFalse(r['steps']);self.assertEqual(len(bytes.fromhex(r['fault_frame_hex'])),40)

    def test_unsupported_does_not_resume_or_modify_memory_after_vmexit(self):
        r=self.case('unsupported-service');self.assertNotIn('resumed_state',r)
        self.assertFalse(r['memory_differences']['after_call->after_decision'])
        self.assertEqual(bytes.fromhex(r['result_hex']),bytes(48))

    def test_success_prepares_descriptor_but_no_completion_or_payload_change(self):
        r=self.case('synthetic-success');raw=bytes.fromhex(r['result_hex'])
        self.assertEqual(int.from_bytes(raw[4:8],'little'),1);self.assertEqual(raw[12:16],bytes(4))
        self.assertEqual(int.from_bytes(raw[16:20],'little'),0x20)
        self.assertFalse(r['tmr_mapping_completed']);self.assertFalse(r['psp_state_created'])
        self.assertTrue(r['verification']['payload_unchanged'])

    def test_error_selects_error_path_without_descriptor(self):
        r=self.case('synthetic-error');raw=bytes.fromhex(r['result_hex'])
        self.assertEqual(int.from_bytes(raw[:4],'little'),22);self.assertEqual(int.from_bytes(raw[8:12],'little'),1)
        self.assertEqual(raw[16:],bytes(32));self.assertNotEqual(r['result_hex'],self.case('synthetic-success')['result_hex'])

    def test_wrong_site_and_selector_are_rejected_by_executed_host(self):
        for name in ('wrong-site','wrong-selector'):
            r=self.case(name);self.assertEqual(r['outcome'],'rejected');self.assertNotIn('resumed_state',r)
            self.assertEqual(r['decision']['action'],'reject-unexpected-call')
            self.assertFalse(r['memory_differences']['after_call->after_decision'])

    def test_repeated_success_is_deterministic_in_trace_and_memory(self):
        suite=json.loads((MATRIX/'suite.json').read_text());self.assertTrue(all(suite['determinism'].values()))
        a=self.case('synthetic-success');b=self.case('synthetic-success-repeat')
        self.assertEqual(a['steps'],b['steps']);self.assertEqual(a['memory_differences'],b['memory_differences'])

    def test_tampered_synthetic_completion_or_native_count_rejected(self):
        for key,value in [('tmr_mapping_completed',True),('native_instruction_credit',28)]:
            with tempfile.TemporaryDirectory() as tmp:
                dest=Path(tmp)/'capture';shutil.copytree(MATRIX/'synthetic-success',dest)
                report=json.loads((dest/'report.json').read_text());report[key]=value
                (dest/'report.json').write_text(json.dumps(report))
                with self.assertRaises(AssertionError):verify_capture(dest)

    def test_original_kernel_and_replayed_native_stop_preserved(self):
        self.assertEqual(sha256(KERNEL),EXPECTED)
        p=EVIDENCE/'native-policy-01/native-cr3-kernel-map-continuity-lab'
        evidence=json.loads((p/'vmmcall-hle-observation.json').read_text());proof=json.loads((p/'independent-verification.json').read_text())
        self.assertTrue(proof['passed']);self.assertEqual(evidence['calling_function'],SONY_WRAPPER)
        self.assertEqual(evidence['decision']['action'],'retain-real-stop');self.assertIsNone(evidence['decision']['return_rax'])
        self.assertFalse(evidence['synthetic_response_applied']);self.assertFalse(evidence['original_instruction_attempted'])
