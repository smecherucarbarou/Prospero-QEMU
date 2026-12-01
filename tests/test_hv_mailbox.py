"""Focused checks for the authored mailbox profile and its QEMU boundaries."""
import os
import unittest

from ps5lab.experimental_hv.controller import memory_contract
from ps5lab.experimental_hv.dispatcher import Dispatcher
from ps5lab.experimental_hv.mailbox import MAILBOX, MailboxState, Phase
from ps5lab.experimental_hv.mailbox_controller import CASES, run
from ps5lab.experimental_hv.services import laboratory_registry
from ps5lab.experimental_hv.state import GuestState, Outcome


class MailboxTests(unittest.TestCase):
    def state(self, **changes):
        rip = 0xFFFFFFFF80400100
        registers = dict(rip=rip, cs=8, cr3=0x200000, cr0=0x80000001, cr4=0x20,
                         efer=0x1500, rax=MAILBOX, rbx=1, rcx=0x70000,
                         rdx=1, rsi=0x75, rsp=0x6BFF0, r8=0)
        registers.update(changes)
        return GuestState(registers, 0x81, bytes.fromhex('0f01d9'), rip)

    def test_default_off_and_original_origin_isolation(self):
        registry = laboratory_registry(mailbox=MailboxState())
        self.assertNotIn(MAILBOX, laboratory_registry().bindings)
        for selector in (0x14, 0x15):
            self.assertNotIn(selector, registry.bindings)
            with self.subTest(selector=selector):
                result = Dispatcher(registry, enabled=True).dispatch(
                    self.state(rax=selector), memory_contract())
                self.assertEqual(result.outcome, Outcome.UNSUPPORTED)
        result = Dispatcher(registry).dispatch(self.state(), memory_contract())
        self.assertEqual((result.outcome, result.exception), (Outcome.EXCEPTION, 6))
        authored = self.state()
        original = GuestState(authored.registers, authored.exit_reason, authored.opcode,
                              authored.configured_rip, origin='original-Sony-Globe-7.00')
        result = Dispatcher(registry, enabled=True).dispatch(original, memory_contract())
        self.assertFalse(result.resumable)

    def test_submit_checks_scope_and_permissions_before_read(self):
        def unexpected_read(address, size):
            self.fail(f'Read before successful ownership validation at {address:#x}/{size}')

        memory = memory_contract(unexpected_read)
        prepared = MailboxState(Phase.PREPARED, 0x70080, 16)
        dispatch = Dispatcher(laboratory_registry(mailbox=prepared), enabled=True)
        for address, command, status in (
                (0x70001, 0x75, 0x1007), (0x71000, 0x75, 0x1002),
                (0x72000, 0x75, 0x1001), (0x72000, 0x76, 0x1003)):
            with self.subTest(address=address, command=command):
                result = dispatch.dispatch(self.state(rcx=address, rsi=command), memory)
                self.assertEqual((result.status, result.outputs, result.writes),
                                 (status, {'r8': Phase.PREPARED}, ()))

    def test_out_of_order_poll_and_unowned_prepare_do_not_start_request(self):
        dispatch = Dispatcher(laboratory_registry(mailbox=MailboxState()), enabled=True)
        for registers, status in ((dict(rdx=2), 0x1004),
                                  (dict(rdx=0, rcx=0x70ff8, rsi=16), 0x1001),
                                  (dict(rdx=0, rcx=0xfffffffffffffff8, rsi=16), 0x1001)):
            with self.subTest(registers=registers):
                result = dispatch.dispatch(self.state(**registers), memory_contract())
                self.assertEqual((result.status, result.outputs), (status, {'r8': Phase.IDLE}))

    @unittest.skipUnless(os.environ.get('PS5LAB_QEMU'), 'Set PS5LAB_QEMU for fresh mailbox executions')
    def test_fresh_qemu_matrix_and_default_off(self):
        qemu = os.environ['PS5LAB_QEMU']
        for name, enabled in [('completion', False), *((name, True) for name in CASES)]:
            with self.subTest(name=name, enabled=enabled):
                report = run(qemu, name, enabled=enabled)
                self.assertTrue(report['passed'], report.get('error'))
                proof = report['verification']
                self.assertEqual(proof['architectural_ud'], not enabled)
                self.assertEqual(proof['native_instruction_credit'], 0)
                self.assertEqual(proof['guest_resumptions'], proof['vmexits_81'])
