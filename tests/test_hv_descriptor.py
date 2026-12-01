"""Descriptor contracts, real QEMU evidence and original Sony isolation."""
from dataclasses import asdict,replace
import copy
import gzip
import json
import os
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

from ps5lab.experimental_hv.controller import memory_contract
from ps5lab.experimental_hv.descriptor import Descriptor32,DESCRIPTOR,COMMITTED,ERR_TRANSACTION,ERR_ALIGNMENT
from ps5lab.experimental_hv.descriptor_controller import CASES,run
from ps5lab.experimental_hv.descriptor_verify import verify_descriptor_capture
from ps5lab.experimental_hv.dispatcher import Dispatcher
from ps5lab.experimental_hv.memory import GuestMemory,Region
from ps5lab.experimental_hv.services import laboratory_registry,CAPABILITIES
from ps5lab.experimental_hv.state import GuestState,Outcome,Result
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import sha256
from ps5lab.vmmcall_hle_verify import read

ROOT=Path(__file__).resolve().parents[1]
EVIDENCE=ROOT/'evidence/experimental-hv-descriptor'
MATRIX=EVIDENCE/'matrix-validated'


class DescriptorTests(unittest.TestCase):
    def report(self,name):return json.loads(read(MATRIX/name/'report.json'))
    def state(self,**changes):
        r=self.report('valid');regs=dict(r['calls'][0]['observation']['registers'],**changes)
        return GuestState(regs,0x81,bytes.fromhex('0f01d9'),r['manifest']['labels']['call_site'])
    def descriptor(self,**changes):return replace(Descriptor32(32,0,1,0xdecafbad,0x70080,16),**changes)
    def memory(self,d=None,regions=None):
        data=bytearray(bytes([0xa7])*0x2000);data[:32]=(d or self.descriptor()).serialize()
        reader=lambda a,n:bytes(data[a-0x70000:a-0x70000+n])
        return memory_contract(reader) if regions is None else GuestMemory(regions,reader)
    def dispatch(self,state=None,memory=None):
        return Dispatcher(laboratory_registry(descriptors=True),enabled=True).dispatch(state or self.state(),memory or self.memory())
    def image(self,name,phase,role):return read(MATRIX/name/(phase+'-'+role+'.bin'))

    def test_exact_little_endian_layout_and_opaque_roundtrip(self):
        raw=bytes.fromhex('200000000000000001000000adfbcade80000700000000001000000000000000')
        self.assertEqual(self.descriptor().serialize(),raw)
        self.assertEqual(Descriptor32.parse(raw),self.descriptor())

    def test_all_field_widths_reject_negative_overflow_and_boolean(self):
        for field,width in zip(asdict(self.descriptor()),(32,32,32,32,64,64)):
            for value in (-1,1<<width,True):
                with self.assertRaises(ValueError):replace(self.descriptor(),**{field:value}).serialize()
        for data in (bytes(31),bytes(33),bytearray(32)):
            with self.assertRaises(ValueError):Descriptor32.parse(data)

    def test_registry_and_dispatch_are_default_off(self):
        self.assertNotIn(DESCRIPTOR,laboratory_registry().bindings)
        self.assertIn(DESCRIPTOR,laboratory_registry(descriptors=True).bindings)
        result=Dispatcher(laboratory_registry(descriptors=True)).dispatch(self.state(),self.memory())
        self.assertEqual((result.outcome,result.exception),(Outcome.EXCEPTION,6))

    def test_descriptor_capability_only_advertised_when_registered(self):
        state=self.state(rax=CAPABILITIES)
        for enabled,value in ((False,3),(True,7)):
            result=Dispatcher(laboratory_registry(descriptors=enabled),enabled=True).dispatch(state,self.memory())
            self.assertEqual(result.outputs,{'r8':value})

    def test_commit_has_exactly_two_declared_guest_effects(self):
        result=self.dispatch();self.assertEqual((result.outcome,result.status),(Outcome.HANDLED,0))
        self.assertEqual(result.writes,(dict(address=0x70080,bytes_hex='5a'*16),
            dict(address=0x70004,bytes_hex=struct.pack('<I',COMMITTED).hex())))

    def test_opaque_field_values_are_not_authorization_flags(self):
        for opaque in (0,0xffffffff,0xdecafbad):
            result=self.dispatch(memory=self.memory(self.descriptor(opaque0c=opaque)))
            self.assertEqual(result.status,0);self.assertFalse(any(w['address']==0x7000c for w in result.writes))

    def test_ownership_and_read_permission_precede_descriptor_dereference(self):
        def forbidden(a,n):self.fail('Unowned/unreadable descriptor was dereferenced')
        for region in (Region(0x70000,0x1000,'another-guest',writable=True),
                       Region(0x70000,0x1000,'lab-guest',readable=False,writable=True)):
            result=self.dispatch(memory=GuestMemory([region],forbidden))
            self.assertNotEqual(result.status,0);self.assertFalse(result.writes)

    def test_missing_snapshot_is_explicit_failure(self):
        result=self.dispatch(memory=memory_contract());self.assertEqual(result.status,0x1004);self.assertFalse(result.writes)

    def test_alias_range_alignment_and_unsupported_errors_are_distinct(self):
        for state,d,status in [(self.state(rcx=0x70001),self.descriptor(),ERR_ALIGNMENT),
                (self.state(),self.descriptor(word10=0x70010),0x1005),
                (self.state(),self.descriptor(word10=0xfffffffffffffff0,word18=32),0x1001),
                (self.state(),self.descriptor(word08=2),0x1003)]:
            result=self.dispatch(state,self.memory(d));self.assertEqual(result.status,status);self.assertFalse(result.writes)

    def test_transaction_failure_plan_has_no_committed_writes(self):
        memory=self.memory();before=memory.read(0x70000,256)
        result=self.dispatch(self.state(rdx=1),memory)
        self.assertEqual((result.outcome,result.status,result.writes),(Outcome.ERROR,ERR_TRANSACTION,()))
        self.assertEqual(memory.read(0x70000,256),before)

    def test_dispatcher_rejects_undeclared_descriptor_field_and_failed_write(self):
        for at,status,outcome in ((0x70008,0,Outcome.HANDLED),(0x70080,ERR_TRANSACTION,Outcome.ERROR)):
            registry=laboratory_registry(descriptors=True);spec,_=registry.bindings[DESCRIPTOR]
            registry.bindings[DESCRIPTOR]=(spec,lambda s,m:Result(outcome,status,writes=(dict(address=at,bytes_hex='01'),)))
            with self.assertRaises(ValueError):Dispatcher(registry,enabled=True).dispatch(self.state(),self.memory())

    def test_all_live_descriptor_cases_replay_raw_rsp_and_snapshots(self):
        suite=json.loads((MATRIX/'suite.json').read_text());self.assertTrue(suite['passed'])
        self.assertEqual({r['name'] for r in suite['cases']},set(CASES))
        for name in CASES:
            with self.subTest(name=name):self.assertTrue(verify_descriptor_capture(MATRIX/name)['passed'])

    def test_live_valid_changes_only_target_and_lab_marker(self):
        before=self.image('valid','call0_before','payload');after=self.image('valid','call0_resumed','payload')
        expected=bytearray(before);expected[0x80:0x90]=bytes([0x5a])*16;struct.pack_into('<I',expected,4,COMMITTED)
        self.assertEqual(after,expected);self.assertEqual(after[12:16],bytes.fromhex('adfbcade'))

    def test_live_range_end_and_maximum_length(self):
        for name,at,size in (('valid-last-byte',0xfff,1),('valid-maximum',0x80,256)):
            before=self.image(name,'call0_before','payload');after=self.image(name,'call0_resumed','payload')
            expected=bytearray(before);expected[at:at+size]=bytes([0x5a])*size;struct.pack_into('<I',expected,4,COMMITTED)
            self.assertEqual(after,expected)

    def test_live_errors_preserve_full_payload_and_ledger(self):
        for name in ('misaligned','descriptor-readonly','descriptor-unowned','target-readonly','target-unowned',
                     'cross-boundary','overflow','zero-length','oversize','bad-size','bad-status','alias',
                     'unsupported-operation','bad-mode','bad-byte','sony-unsupported','sony-rollback-unsupported'):
            self.assertEqual(self.image(name,'call0_before','payload'),self.image(name,'call0_resumed','payload'))
            self.assertEqual(self.image(name,'call0_before','mailbox')[0x300:0x320],self.image(name,'call0_resumed','mailbox')[0x300:0x320])

    def test_live_rollback_proves_intermediate_write_and_restoration(self):
        r=self.report('rollback');phases=r['calls'][0]['transaction_phases']
        before=self.image('rollback','call0_before','payload');staged=self.image('rollback',phases['staged'],'payload')
        restored=self.image('rollback',phases['rolledback'],'payload')
        self.assertNotEqual(before,staged);self.assertEqual(before,restored)
        self.assertEqual(r['verification']['verified_live_rollbacks'],1)

    def test_live_multiple_calls_preserve_committed_ledger_across_failure(self):
        r=self.report('multiple');self.assertEqual(len(r['calls']),4)
        self.assertEqual([x['resumed_state']['rax'] for x in r['calls']],[0,0,ERR_TRANSACTION,0])
        self.assertEqual(r['calls'][0]['resumed_state']['r8'],7)
        self.assertEqual(self.image('multiple','call2_before','mailbox')[0x300:0x320],
                         self.image('multiple','call2_resumed','mailbox')[0x300:0x320])
        self.assertEqual(struct.unpack_from('<4Q',self.image('multiple','final','mailbox'),0x300),(0,1,0x70080,16))

    def test_every_live_resume_advances_three_and_preserves_other_registers(self):
        for name in CASES:
            for entry in self.report(name)['calls']:
                before=entry['observation']['registers'];after=entry['resumed_state']
                allowed={'rip','rax','r8'} if before['rax']==CAPABILITIES else {'rip','rax'}
                self.assertEqual(after['rip'],before['rip']+3)
                self.assertTrue(all(after[k]==v for k,v in before.items() if k not in allowed))

    def test_disabled_live_descriptor_receives_architectural_ud(self):
        r=verify_descriptor_capture(EVIDENCE/'default-off-validated/default-off')
        self.assertFalse(r['actual_vmexit_81']);self.assertFalse(r['guest_resumed'])

    def test_live_repeatability_is_byte_and_step_exact(self):
        self.assertTrue(all(json.loads((MATRIX/'suite.json').read_text())['determinism'].values()))

    def test_sony_selectors_remain_unsupported_and_sony_bytes_intact(self):
        for selector in (0x14,0x15):
            for enabled in (False,True):self.assertNotIn(selector,laboratory_registry(descriptors=enabled).bindings)
            result=self.dispatch(self.state(rax=selector));self.assertEqual((result.outcome,result.status),(Outcome.UNSUPPORTED,0x1003))
        self.assertEqual(sha256(KERNEL),EXPECTED)

    def test_tampered_physical_snapshot_and_synthetic_success_fail_verification(self):
        for tamper in ('snapshot','result'):
            with tempfile.TemporaryDirectory() as directory:
                p=Path(directory)/'capture';shutil.copytree(MATRIX/'rollback',p)
                if tamper=='snapshot':
                    f=p/'call0_resumed-payload.bin.gz';raw=bytearray(gzip.decompress(f.read_bytes()));raw[0x80]^=1;f.write_bytes(gzip.compress(raw))
                else:
                    r=json.loads(read(p/'report.json'));r['calls'][0]['planned_result']['status']=0;(p/'report.json').write_text(json.dumps(r))
                with self.assertRaises(AssertionError):verify_descriptor_capture(p)

    def test_reference_hv_and_hle_images_remain_byte_identical(self):
        r=json.loads((EVIDENCE/'reference-byte-comparison.json').read_text())
        self.assertTrue(r['all_identical']);self.assertEqual(len(r['hv']),13);self.assertEqual(len(r['hle']),7)

    def test_rea_descriptor_sources_ordering_and_unknowns_are_recorded(self):
        r=json.loads((EVIDENCE/'rea/descriptor-contract.json').read_text())
        self.assertEqual([(f['offset'],f['width']) for f in r['descriptor']['fields']],[(0,4),(4,4),(8,4),(12,4),(16,8),(24,8)])
        self.assertEqual(r['kernel_sequence'][0]['event'],'hypercall-0x14')
        self.assertTrue(r['unknown_platform_effects']);self.assertFalse(r['sony_service_implemented'])

    @unittest.skipUnless(os.environ.get('PS5LAB_QEMU'),'Set PS5LAB_QEMU for fresh live executions')
    def test_fresh_qemu_transaction_resume_rejection_and_disabled_exception(self):
        for name,enabled in (('multiple',True),('target-readonly',True),('valid',False)):
            with self.subTest(name=name,enabled=enabled):
                r=run(os.environ['PS5LAB_QEMU'],'regression-'+name,CASES[name],enabled=enabled)
                self.assertTrue(r['passed'],r.get('error'));self.assertEqual(r['verification']['guest_resumed'],enabled)
