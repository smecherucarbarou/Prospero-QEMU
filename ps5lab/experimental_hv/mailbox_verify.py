"""Replay authored SVM transitions and check independent mailbox postconditions."""
from dataclasses import asdict
import json
from pathlib import Path
import re
import struct

from ..vmmcall_hle_verify import read
from .mailbox import MAILBOX, MailboxState
from .verify import verify_raw, verify_scalar_segments


# RDX, RCX, RSI, expected RAX, expected R8, persistent ledger phase.
PREPARE = (0, 0x70080, 16, 0, 1, 1)
SUBMIT = (1, 0x70000, 0x75, 0, 2, 2)
COMPLETE = (2, 0x70000, 0, 0, 3, 0)
ROLLBACK = (3, 0, 0, 0, 0, 0)
EXPECTED = {
    0: (PREPARE, SUBMIT, COMPLETE),
    1: (PREPARE, SUBMIT, (2, 0x70000, 1, 0x1006, 4, 4), ROLLBACK, PREPARE, SUBMIT, COMPLETE),
    2: ((2, 0x70000, 0, 0x1004, 0, 0), PREPARE,
        (1, 0x72000, 0x76, 0x1003, 1, 1), (1, 0x71000, 0x75, 0x1002, 1, 1), ROLLBACK),
    3: (PREPARE, SUBMIT, (2, 0x70000, 0, 0x1005, 2, 2), ROLLBACK),
}


def verify_mailbox_capture(directory):
    path = Path(directory)
    report = json.loads(read(path/'report.json'))
    assert report['schema'] == 'experimental-hv-mailbox-v1'
    manifest = report['manifest']
    case, labels = manifest['case'], manifest['labels']
    enabled = case['enabled']
    selectors = {binding['selector'] for binding in manifest['registry']}
    assert (MAILBOX in selectors) == enabled and not selectors & {0x14, 0x15}
    _, _, images, observed, events = verify_raw(path, report)
    verify_scalar_segments(report, images)
    continues = [event for event in events if event['mode'] == 'c']
    calls = report['calls']
    expected = EXPECTED[case['mailbox_case']]
    assert len(calls) == (len(expected) if enabled else 1)
    assert len(continues) == (1 + 2*len(calls) if enabled else 2)
    assert continues[0]['after'] == calls[0]['observation']['registers']
    trace = (path/'qemu-trace.log').read_text()
    transitions = []
    previous = MailboxState()
    initial_payload = images['call0_before']['payload']
    for index, (entry, contract) in enumerate(zip(calls, expected)):
        operation, pointer, argument, status, result_phase, ledger_phase = contract
        base = f'call{index}'
        before = entry['observation']['registers']
        after = entry['after_call']
        assert before['rip'] == labels['call_site']
        assert entry['observation']['instruction'] == dict(rip=before['rip'], bytes_hex='0f01d9')
        exit_event = continues[1+2*index]
        assert observed(before['rip'], b'\x0f\x01\xd9', continues[2*index]['end'], exit_event['start'])
        assert exit_event['before'] == before and exit_event['after'] == after
        assert (before['rax'], before['rbx'], before['rdx'], before['rcx'], before['rsi']) == (
            MAILBOX, 1, operation, pointer, argument)
        original, exited = images[base+'_before'], images[base+'_exit']
        assert MailboxState.from_snapshot(original['mailbox']) == previous
        assert original['payload'] == exited['payload']
        assert MailboxState.from_snapshot(exited['mailbox']) == previous
        if not enabled:
            assert after['rip'] == labels['ud_handler'] and report['final_registers'] == after
            assert not report['steps'] and re.search(r'v=06 e=0000', trace)
            frame = bytes.fromhex(entry['fault_frame_hex'])
            assert observed(after['rsp'], frame)
            assert struct.unpack('<5Q', frame) == (before['rip'], before['cs'], before['eflags'] | 0x10000,
                                                   before['rsp'], before['ss'])
            continue
        vmcb = exited['vmcb']
        assert after['rip'] == labels['vmexit_observation']
        assert struct.unpack_from('<Q', vmcb, 0x70)[0] == 0x81
        assert struct.unpack_from('<Q', vmcb, 0x578)[0] == before['rip']
        assert struct.unpack_from('<Q', vmcb, 0x5f8)[0] == MAILBOX
        dispatched, resumed, following = [images[base+suffix] for suffix in ('_dispatch','_resumed','_next')]
        host, caller = report['segments'][2*index:2*index+2]
        resume_event = continues[2+2*index]
        assert (host['first'], host['last'], host['before']) == (base+'_exit', base+'_dispatch', after)
        assert host['after'] == resume_event['before'] and host['after']['rip'] == labels['response_ready']
        resumed_state = dict(before, rax=status, r8=result_phase, rip=before['rip']+3)
        assert resumed_state == entry['resumed_state'] == resume_event['after']
        assert (caller['first'], caller['last'], caller['before']) == (base+'_resumed', base+'_next', resumed_state)
        next_registers = calls[index+1]['observation']['registers'] if index+1 < len(calls) else report['final_registers']
        assert caller['after'] == next_registers
        assert entry['planned_result']['status'] == status and entry['planned_result']['outputs'] == {'r8': result_phase}
        assert not entry['planned_result']['writes']

        # The six-word ledger and the host's read-only payload contract are independent
        # of both the assembly and the planner. Disabled and rejected calls stay inert.
        persisted = MailboxState(ledger_phase, 0x70080, 16) if ledger_phase else MailboxState()
        if ledger_phase in (2, 4):
            persisted = MailboxState(ledger_phase, 0x70080, 16, 0x70000, 0x75, 0xdecafbad)
        for snapshot in (dispatched, resumed, following):
            assert MailboxState.from_snapshot(snapshot['mailbox']) == persisted
        assert dispatched['payload'] == resumed['payload'] == original['payload']
        assert following['payload'][32:] == initial_payload[32:]
        accepted_read = operation in (1, 2) and status in (0, 0x1005, 0x1006)
        for step in (s for s in report['steps'] if s['phase'] == host['phase']):
            for access in step['writes_after']:
                address = access['address']
                end = address + len(bytes.fromhex(access['bytes_hex']))
                assert end <= 0x70000 or address >= 0x80000
            for access in step['reads']:
                address = access['address']
                end = address + len(bytes.fromhex(access['bytes_hex']))
                if address < 0x80000 and end > 0x70000:
                    assert accepted_read and 0x70000 <= address < end <= 0x70020
        transitions.append(dict(operation=operation, status=status, returned_phase=result_phase,
                                ledger_before=asdict(previous), ledger_after=asdict(persisted)))
        previous = persisted
    if enabled:
        assert len(report['segments']) == 2*len(calls) and previous == MailboxState()
        assert report['final_registers']['rip'] == labels['guest_finished']
        assert not re.search(r'v=0[6d] e=', trace)
        opaque = 0xdeadcafe if case['mailbox_case'] == 3 else 0xdecafbad
        descriptor = struct.pack('<IIIIQQ', 32, 0, 1, opaque, 0x70080, 16)
        assert initial_payload[:32] == b'\xa7'*32 and following['payload'][:32] == descriptor
    return dict(passed=True, vmexits_81=len(calls) if enabled else 0,
                guest_resumptions=len(calls) if enabled else 0, architectural_ud=not enabled,
                verified_authored_steps=len(report['steps']), physical_snapshots_verified=True,
                raw_rsp_replayed=True, transitions=transitions, native_instruction_credit=0)
