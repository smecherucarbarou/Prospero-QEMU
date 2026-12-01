"""Focused contracts and fresh QEMU execution for the opt-in TMR mailbox profile."""
from dataclasses import replace
import os
import unittest

from ps5lab.experimental_hv.dispatcher import Dispatcher
from ps5lab.experimental_hv.mailbox import MAILBOX
from ps5lab.experimental_hv.mailbox_controller import run, TMR_CASES
from ps5lab.experimental_hv.memory import GuestMemory, Region, MemoryFault
from ps5lab.experimental_hv.services import laboratory_registry
from ps5lab.experimental_hv.state import GuestState, Outcome
from ps5lab.experimental_hv.tmr import TmrState, memory_contract, validate_interval


class TmrTests(unittest.TestCase):
    def state(self, **changes):
        rip=0xffffffff80400100
        registers=dict(rip=rip,cs=8,cr3=0x80000,cr0=0x80000001,cr4=0x20,
                       efer=0x1500,rax=MAILBOX,rbx=1,rcx=0x300000,rdx=0,
                       rsi=0x10000,rdi=1,rsp=0x6bff0,r8=0)
        registers.update(changes)
        return GuestState(registers,0x81,bytes.fromhex('0f01d9'),rip)

    def test_interval_permissions_padding_alignment_and_protected_allocations(self):
        memory=memory_contract()
        validate_interval(memory,0x300000,0x10000)
        validate_interval(memory,0x310000,0x10000)
        for address,size in ((0x320000,0x10000),(0x300001,0x10000),(0x300000,0),
                             (0x310000,0x20000),(0xffffffffffff0000,0x20000)):
            with self.subTest(address=address,size=size),self.assertRaises(MemoryFault):
                validate_interval(memory,address,size)
        # Protection takes precedence even if an incorrect owner grants the table RAM.
        bad=GuestMemory([Region(0x80000,0xb000,'lab-guest',writable=True)])
        with self.assertRaises(MemoryFault) as error:
            validate_interval(bad,0x80000,0x10000)
        self.assertEqual(error.exception.status,0x1008)
        readonly=GuestMemory([Region(0x300000,0x10000,'lab-guest')])
        with self.assertRaises(MemoryFault) as error:
            validate_interval(readonly,0x300000,0x10000)
        self.assertEqual(error.exception.status,0x1002)
        with self.assertRaises(MemoryFault):
            memory.validate(0x300000,257)

    def test_default_off_sony_origin_and_selectors_remain_unsupported(self):
        registry=laboratory_registry(mailbox=TmrState())
        self.assertNotIn(MAILBOX,laboratory_registry().bindings)
        state=self.state()
        result=Dispatcher(registry).dispatch(state,memory_contract())
        self.assertEqual((result.outcome,result.exception),(Outcome.EXCEPTION,6))
        original=replace(state,origin='original-Sony-Globe-7.00')
        self.assertFalse(Dispatcher(registry,enabled=True).dispatch(original,memory_contract()).resumable)
        for selector in (0x14,0x15):
            result=Dispatcher(registry,enabled=True).dispatch(self.state(rax=selector),memory_contract())
            self.assertEqual((result.outcome,result.status,result.writes),(Outcome.UNSUPPORTED,0x1003,()))

    def test_preparation_rejects_reuse_and_wrong_identifier_allocation(self):
        for mailbox,state,status in (
                (TmrState(phase=3),self.state(),0x1004),
                (TmrState(committed=2),self.state(),0x1004),
                (TmrState(),self.state(rdi=6),0x1005),
                (TmrState(),self.state(rdi=9),0x1003)):
            result=Dispatcher(laboratory_registry(mailbox=mailbox),enabled=True).dispatch(state,memory_contract())
            self.assertEqual(result.status,status)
            self.assertFalse(result.writes)

    @unittest.skipUnless(os.environ.get('PS5LAB_QEMU'),'Set PS5LAB_QEMU for fresh TMR fixtures')
    def test_fresh_qemu_transactions_rollback_rejections_and_default_off(self):
        for name,enabled in [('tmr-completion',False),*((name,True) for name in TMR_CASES)]:
            with self.subTest(name=name,enabled=enabled):
                report=run(os.environ['PS5LAB_QEMU'],name,enabled=enabled,tmr=True)
                self.assertTrue(report['passed'],report.get('error'))
                proof=report['verification']
                self.assertEqual(proof['vmexits_81'],proof['guest_resumptions'])
                self.assertEqual(proof['architectural_ud'],not enabled)
                self.assertEqual(proof['native_instruction_credit'],0)
