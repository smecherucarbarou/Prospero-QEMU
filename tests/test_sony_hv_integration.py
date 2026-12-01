"""Observation bridge isolation and malformed-original-state rejection."""
import copy
import inspect
import json
from pathlib import Path
import unittest
from types import SimpleNamespace
from zipfile import ZipFile
from ps5lab.experimental_hv.sony_probe import compare_tmr_contract
from ps5lab.experimental_hv.tmr import contract,TmrPhase
from ps5lab.experimental_hv.dispatcher import Dispatcher
from ps5lab.experimental_hv.services import laboratory_registry
from ps5lab.experimental_hv.sony_probe import inspect_observation,RIP
from ps5lab.globe_handoff_probe import run_once

ROOT=Path(__file__).resolve().parents[1]
SAVED=ROOT/'evidence/vmmcall-lab/native-final/native-cr3-kernel-map-continuity-lab/vmmcall-observation.json'


class SonyHvIntegrationTests(unittest.TestCase):
    def observation(self):return json.loads(SAVED.read_text())

    def test_runner_flag_defaults_off(self):
        self.assertIs(inspect.signature(run_once).parameters['sony_hv_integration_probe'].default,False)
        self.assertIs(inspect.signature(run_once).parameters['sony_tmr_contract_probe'].default,False)

    def tmr_capture(self):
        with ZipFile(ROOT/'evidence/tmr-memory-correction/capture.zip') as capture:
            report=json.loads(capture.read('report.json'))
            images={r['pa']:capture.read(Path(r['path']).name) for r in report['pmap_final_regions']}
        regions=report['handoff']['plan']['pmap_regions']
        memory=SimpleNamespace(pmap_regions=copy.deepcopy(regions),buffers=[images[r['pa']] for r in regions])
        return report['vmmcall_observation'],memory

    def test_tmr_policy_comparison_reuses_native_ownership_and_preserves_state(self):
        obs,memory=self.tmr_capture()
        before=copy.deepcopy(obs)
        buffers=list(memory.buffers)
        result=compare_tmr_contract(obs,memory)
        self.assertEqual(obs,before)
        self.assertEqual(memory.buffers,buffers)
        self.assertEqual(result['policy'],contract())
        self.assertIn(obs['registers']['cr3'],result['active_table_pages_in_request'])
        self.assertTrue(result['checks']['aligned'])
        self.assertTrue(result['checks']['identifier_supported'])
        for key in ('bounded_length','matches_lab_allocation','complete_recorded_backing','lab_owner',
                    'disjoint_from_active_tables','native_svm_exit_observed','efer_svme','selector_registered'):
            self.assertFalse(result['checks'][key],key)
        self.assertEqual(result['transaction_sidecar']['after']['phase'],TmrPhase.UNSUPPORTED_PLATFORM_OPERATION)
        self.assertEqual(result['guest_writes'],[])
        self.assertFalse(result['resume_authorized'])
        self.assertFalse(result['descriptor_lifecycle']['initialized'])
        self.assertFalse(result['mailbox_lifecycle']['completion_observed'])

    def test_tmr_comparison_refuses_divergent_live_allocation_ownership(self):
        obs,memory=self.tmr_capture()
        memory.pmap_regions[0]['owner']='lab-guest'
        with self.assertRaisesRegex(ValueError,'ownership differs'):
            compare_tmr_contract(obs,memory)

    def test_registry_query_never_dispatches_or_authorizes_resume(self):
        for enabled in (False,True):
            d=Dispatcher(laboratory_registry(descriptors=True),enabled=enabled)
            for selector in (0x14,0x15,0x4c480003):
                r=d.inspect_selector(selector)
                self.assertEqual(r['registered'],selector==0x4c480003)
                self.assertFalse(r['dispatch_performed'] or r['result_applied'] or r['resume_authorized'])

    def test_selector_width_validation(self):
        for value in (-1,1<<64,True):
            with self.assertRaises(ValueError):Dispatcher(laboratory_registry()).inspect_selector(value)

    def test_original_observation_unchanged_and_platform_unsupported(self):
        obs=self.observation();before=copy.deepcopy(obs);r=inspect_observation(obs)
        self.assertEqual(obs,before);self.assertEqual(r['platform_service'],'unsupported')
        self.assertEqual(r['instruction']['rip'],RIP)
        self.assertFalse(r['response_applied'] or r['rip_modified'] or r['architecture']['vmexit_observed'])
        self.assertEqual(r['architecture']['expected_exception'],6)

    def test_call_site_selector_opcode_origin_and_attempt_mismatch_rejected(self):
        for key,value in [('rip',RIP+3),('rax',0xe)]:
            obs=self.observation();obs['registers'][key]=value
            with self.assertRaises(ValueError):inspect_observation(obs)
        for key,value in [('origin','authored-lab-guest'),('instruction_attempted',True),('retired',True),('cpl',3),('instruction',dict(rip=RIP,bytes_hex='909090'))]:
            obs=self.observation();obs[key]=value
            with self.assertRaises(ValueError):inspect_observation(obs)

    def test_ownership_gaps_reported_without_granting_lab_access(self):
        r=inspect_observation(self.observation());self.assertFalse(r['ownership']['complete'])
        self.assertTrue(r['ownership']['unowned_intervals_not_read'])
        self.assertFalse(r['ownership']['access_authorized'] or r['ownership']['lab_guest_ownership_granted'])

    def test_missing_or_overlapping_ownership_evidence_rejected(self):
        for mutation in ('gap','owner'):
            obs=self.observation();a=obs['argument_memory']
            if mutation=='gap':a['unowned_intervals_not_read']=[]
            else:a['owned_physical_intersections'][0]['owner']['size']=1
            with self.assertRaises(ValueError):inspect_observation(obs)

    def test_future_descriptor_is_stack_bytes_not_completed_operation(self):
        obs=self.observation();r=inspect_observation(obs);d=r['descriptor_dependency']
        self.assertEqual(d['future_va'],(obs['frame_chain'][0]['parent_frame']-0x50)&~31)
        self.assertEqual(len(bytes.fromhex(d['current_bytes_hex'])),32)
        self.assertFalse(d['initialized'] or d['submitted'])

    def test_unreliable_frame_or_outside_stack_descriptor_rejected(self):
        for field,value in [('reliable',False),('parent_frame',0)]:
            obs=self.observation();obs['frame_chain'][0][field]=value
            with self.assertRaises(ValueError):inspect_observation(obs)

    def test_live_integration_report_matches_observation(self):
        p=ROOT/'evidence/sony-hv-integration/live-01/native-cr3-kernel-map-continuity-lab'
        report=json.loads((p/'sony-hv-integration.json').read_text())
        self.assertEqual(report,inspect_observation(json.loads((p/'vmmcall-observation.json').read_text())))
        proof=json.loads((p/'independent-verification.json').read_text())
        self.assertTrue(proof['passed']);self.assertEqual(report['controls']['cr3'],0x14575000)
