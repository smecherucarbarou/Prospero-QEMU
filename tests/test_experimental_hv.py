"""Original HV contracts plus independently replayed real TCG/SVM executions."""
from dataclasses import replace
import copy
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

from ps5lab.experimental_hv.controller import memory_contract
from ps5lab.experimental_hv.dispatcher import Dispatcher
from ps5lab.experimental_hv.memory import GuestMemory,Region,MemoryFault
from ps5lab.experimental_hv.services import (laboratory_registry,Registry,CAPABILITIES,MEMORY_FILL,UNSUPPORTED,
    ERR_PERMISSION,ERR_RANGE,ERR_UNSUPPORTED,ERR_ARGUMENT)
from ps5lab.experimental_hv.state import GuestState,Result,Outcome
from ps5lab.experimental_hv.verify import verify_capture
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import sha256

ROOT=Path(__file__).resolve().parents[1]
EVIDENCE=ROOT/'evidence/experimental-hv'
MATRIX=EVIDENCE/'matrix-validated'


class ExperimentalHvTests(unittest.TestCase):
    def report(self,name):return json.loads((MATRIX/name/'report.json').read_text())
    def state(self,**changes):
        r=self.report('capabilities');regs=dict(r['observation']['registers'],**changes)
        return GuestState(regs,0x81,bytes.fromhex('0f01d9'),r['manifest']['labels']['call_site'])
    def dispatch(self,state):return Dispatcher(laboratory_registry(),enabled=True).dispatch(state,memory_contract())

    def test_default_off_requests_architectural_exception(self):
        state=self.state();before=copy.deepcopy(state.registers)
        result=Dispatcher(laboratory_registry()).dispatch(state,memory_contract())
        self.assertEqual((result.outcome,result.exception),(Outcome.EXCEPTION,6));self.assertFalse(result.resumable)
        self.assertEqual(state.registers,before)

    def test_invalid_exit_site_opcode_and_origin_do_not_resume(self):
        for changes in (dict(exit_reason=0x80),dict(configured_rip=0),dict(opcode=bytes(3)),dict(origin='Sony')):
            result=self.dispatch(replace(self.state(),**changes));self.assertEqual(result.outcome,Outcome.INVALID_STATE)
            with self.assertRaises(ValueError):self.state().apply(result)

    def test_invalid_cpu_and_register_states_rejected(self):
        for changes in (dict(cs=3),dict(cr3=1),dict(cr0=1),dict(cr4=0),dict(efer=0),dict(rax=-1)):
            self.assertEqual(self.dispatch(self.state(**changes)).outcome,Outcome.INVALID_STATE)
        state=self.state();del state.registers['rsp']
        self.assertEqual(self.dispatch(state).outcome,Outcome.INVALID_STATE)

    def test_svme_clear_requests_ud_not_success(self):
        state=self.state();state.registers['efer']&=~0x1000
        result=self.dispatch(state);self.assertEqual((result.outcome,result.exception),(Outcome.EXCEPTION,6))

    def test_capabilities_has_only_declared_outputs(self):
        result=self.dispatch(self.state());self.assertEqual((result.status,result.outputs,result.writes),(0,{'r8':3},()))
        after=self.state().apply(result);before=self.state().registers
        self.assertEqual({k for k in before if before[k]!=after[k]},{'rax','rip','r8'})

    def test_memory_fill_is_bounded_and_owned(self):
        result=self.dispatch(self.state(rax=MEMORY_FILL,rcx=0x70020,rdx=16,rsi=0x5a))
        self.assertEqual(result.outcome,Outcome.HANDLED);self.assertEqual(result.writes,(dict(address=0x70020,bytes_hex='5a'*16),))

    def test_readonly_and_unowned_ranges_have_explicit_distinct_errors(self):
        for address,status in ((0x71020,ERR_PERMISSION),(0x72020,ERR_RANGE),(0x70ff8,ERR_RANGE)):
            result=self.dispatch(self.state(rax=MEMORY_FILL,rcx=address,rdx=16,rsi=0x5a))
            self.assertEqual(result.status,status);self.assertFalse(result.writes)

    def test_zero_oversize_overflow_and_bad_fill_byte_do_not_write(self):
        for address,length,value,status in [(0x70020,0,1,ERR_RANGE),(0x70000,257,1,ERR_RANGE),
                (0xfffffffffffffff0,32,1,ERR_RANGE),(0x70020,16,256,ERR_ARGUMENT)]:
            result=self.dispatch(self.state(rax=MEMORY_FILL,rcx=address,rdx=length,rsi=value))
            self.assertEqual(result.status,status);self.assertFalse(result.writes)

    def test_abi_version_error_propagates(self):self.assertEqual(self.dispatch(self.state(rbx=2)).status,ERR_ARGUMENT)

    def test_unknown_and_sony_selector_are_not_registered_successes(self):
        for selector in (UNSUPPORTED,0x4c48abcd,0x14):
            result=self.dispatch(self.state(rax=selector));self.assertEqual((result.outcome,result.status),(Outcome.UNSUPPORTED,ERR_UNSUPPORTED))
            self.assertFalse(result.writes);self.assertFalse(result.outputs)

    def test_registry_rejects_duplicate_or_unvalidated_platform_service(self):
        registry=laboratory_registry();spec,handler=next(iter(registry.bindings.values()))
        with self.assertRaises(ValueError):registry.register(spec,handler)
        with self.assertRaisesRegex(ValueError,'Sony'):Registry().register(replace(spec,selector=0x14),handler)
        with self.assertRaises(ValueError):Registry().register(replace(spec,selector=0x5555,namespace='platform'),handler)

    def test_all_future_service_contract_fields_are_explicit(self):
        for row in laboratory_registry().describe():
            for key in ('selector','inputs','output_registers','memory_access','allowed_side_effects','errors','preconditions','postconditions','evidence','backend_handler'):
                self.assertTrue(row[key])
        self.assertTrue(laboratory_registry().bindings[MEMORY_FILL][0].memory_ranges)

    def test_undeclared_register_or_memory_effects_are_rejected(self):
        spec= laboratory_registry().bindings[CAPABILITIES][0]
        for result in (Result(Outcome.HANDLED,0,{'rcx':3}),Result(Outcome.HANDLED,0,writes=(dict(address=0x70020,bytes_hex='5a'),)),Result(Outcome.UNSUPPORTED,0)):
            registry=Registry();registry.register(spec,lambda s,m,result=result:result)
            with self.assertRaises(ValueError):Dispatcher(registry,enabled=True).dispatch(self.state(),memory_contract())

    def test_memory_owners_cannot_overlap_or_be_impersonated(self):
        with self.assertRaises(ValueError):GuestMemory([Region(0x70000,0x2000,'a'),Region(0x71000,0x1000,'b')])
        with self.assertRaises(MemoryFault):memory_contract().validate(0x70020,16,write=True,owner='other-guest')

    def test_nonresumable_result_cannot_advance_guest(self):
        for outcome in (Outcome.INVALID_STATE,Outcome.EXCEPTION):
            with self.assertRaises(ValueError):self.state().apply(Result(outcome,exception=6))

    def test_all_thirteen_live_captures_replay_independently(self):
        suite=json.loads((MATRIX/'suite.json').read_text());self.assertTrue(suite['passed']);self.assertEqual(len(suite['cases']),13)
        for report in suite['cases']:
            with self.subTest(case=report['name']):self.assertTrue(verify_capture(MATRIX/report['name'])['passed'])

    def test_actual_vmexit_dispatch_resume_and_rip_increment(self):
        r=self.report('fill-valid');self.assertTrue(r['verification']['actual_vmexit_81']);self.assertTrue(r['verification']['executed_host_dispatch'])
        self.assertTrue(r['verification']['guest_resumed']);self.assertEqual(r['resumed_state']['rip'],r['observation']['registers']['rip']+3)
        self.assertEqual(r['resumed_state']['rax'],0)

    def test_real_memory_bytes_changed_and_errors_preserve_payload(self):
        for name in ('fill-valid','fill-readonly','fill-unowned','unknown'):
            r=self.report(name)
            def payload(phase):
                item=next(x for x in r['snapshots'][phase] if x['role']=='payload')
                import gzip
                return gzip.decompress((MATRIX/name/(Path(item['path']).name+'.gz')).read_bytes())
            before=payload('before_call');after=payload('final')
            if name=='fill-valid':self.assertEqual(after,before[:0x20]+bytes([0x5a])*16+before[0x30:])
            else:self.assertEqual(after,before)

    def test_unaffected_registers_preserved_for_success_and_error(self):
        for name in ('capabilities','fill-valid','fill-readonly','unknown'):
            r=self.report(name);before=r['observation']['registers'];after=r['resumed_state']
            allowed={'rax','rip','r8'} if name=='capabilities' else {'rax','rip'}
            self.assertTrue(all(after[k]==v for k,v in before.items() if k not in allowed))

    def test_repeatability_includes_all_memory_snapshots_and_step_effects(self):
        self.assertTrue(all(json.loads((MATRIX/'suite.json').read_text())['determinism'].values()))

    def test_default_off_live_guest_receives_real_ud(self):
        r=self.report('default-off');self.assertEqual(r['outcome'],'architectural-ud');self.assertFalse(r['steps'])

    def test_tampered_service_result_or_register_write_rejected(self):
        for key,value in [('native_instruction_credit',23),('planned_result',{'status':0})]:
            with tempfile.TemporaryDirectory() as tmp:
                p=Path(tmp)/'capture';shutil.copytree(MATRIX/'fill-valid',p)
                r=json.loads((p/'report.json').read_text());r[key]=value;(p/'report.json').write_text(json.dumps(r))
                with self.assertRaises(AssertionError):verify_capture(p)

    def test_existing_hle_images_and_original_sony_elf_are_intact(self):
        self.assertEqual(sha256(KERNEL),EXPECTED)
        r=json.loads((EVIDENCE/'reference-byte-comparison.json').read_text());self.assertTrue(r['all_reference_images_identical'])

    def test_rea_contract_retains_direct_facts_and_unknown_platform_semantics(self):
        r=json.loads((EVIDENCE/'rea/contract.json').read_text());self.assertTrue(r['rea_ghidra_observations'])
        self.assertEqual(r['facts']['selector'],0x14);self.assertEqual(r['facts']['rollback_selector'],0x15)
        self.assertTrue(r['unknown']);self.assertFalse(r['sony_service_implemented'])
