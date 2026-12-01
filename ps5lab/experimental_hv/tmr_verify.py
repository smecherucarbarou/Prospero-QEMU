"""Independent TMR ledger postconditions on the existing raw RSP replay."""
from dataclasses import asdict
import json
from pathlib import Path
import re
import struct

from ..vmmcall_hle_verify import read
from .mailbox import MAILBOX
from .tmr import LEDGER, memory_contract, TmrPhase
from .verify import verify_raw, verify_scalar_segments


# operation, pointer, argument, identifier, status, returned phase
FIRST = [(0,0x300000,0x10000,1,0,1),(4,0x70000,0,1,0,2),
         (1,0x70000,0x75,1,0,3),(5,0x70000,0,1,0,4)]
SECOND = [(0,0x310000,0x10000,6,0,1),(4,0x70000,0,6,0,2),
          (1,0x70000,0x75,6,0,3),(5,0x70000,0,6,0,4),(2,0x70000,0,6,0,5)]
EXPECTED = {
    0: FIRST+[(2,0x70000,0,1,0,5)],
    1: FIRST+[(2,0x70000,0,1,0,5)]+SECOND[:4]+[(2,0x70000,1,6,0x1006,6),(3,0,0,6,0,7)],
    2: [(0,0x80000,0x10000,1,0x1008,0),(0,0x320000,0x10000,1,0x1001,0),
        (0,0x300001,0x10000,1,0x1007,0),(0,0x310000,0x20000,1,0x1001,0),
        (6,0,0,1,0x1003,8),(0,0x300000,0x10000,6,0x1005,8)],
    3: FIRST+[(2,0x70000,0,1,0,5)]+SECOND,
}


def verify_tmr_capture(directory):
    p=Path(directory)
    report=json.loads(read(p/'report.json'))
    assert report['schema']=='experimental-hv-tmr-v1'
    _,_,images,observed,events=verify_raw(p,report)
    verify_scalar_segments(report,images)
    case=report['manifest']['case']
    labels=report['manifest']['labels']
    enabled=case['enabled']
    assert case['tmr_lab'] and report['ownership']==[asdict(r) for r in memory_contract().regions]
    selectors={x['selector'] for x in report['manifest']['registry']}
    assert not selectors & {0x14,0x15} and (MAILBOX in selectors)==enabled
    contracts=EXPECTED[case['mailbox_case']]
    calls=report['calls']
    assert len(calls)==(len(contracts) if enabled else 1)
    continues=[e for e in events if e['mode']=='c']
    assert len(continues)==(1+2*len(calls) if enabled else 2)
    assert continues[0]['after']==calls[0]['observation']['registers']
    ledger=[0]*9
    transitions=[]
    for index,(entry,contract) in enumerate(zip(calls,contracts)):
        op,pointer,argument,identifier,status,phase=contract
        base=f'call{index}'
        before=entry['observation']['registers']
        assert before['cr3']==0x80000
        after=entry['after_call']
        assert before['rip']==labels['call_site'] and observed(before['rip'],bytes.fromhex('0f01d9'))
        assert (before['rax'],before['rbx'],before['rdx'],before['rcx'],before['rsi'],before['rdi'])==(
            MAILBOX,1,op,pointer,argument,identifier)
        original=images[base+'_before']
        exited=images[base+'_exit']
        assert LEDGER.unpack_from(original['mailbox'],0x380)==tuple(ledger)
        assert LEDGER.unpack_from(exited['mailbox'],0x380)==tuple(ledger)
        assert continues[1+2*index]['before']==before and continues[1+2*index]['after']==after
        if not enabled:
            assert after['rip']==labels['ud_handler'] and not report['steps']
            frame=bytes.fromhex(entry['fault_frame_hex'])
            assert observed(after['rsp'],frame)
            assert struct.unpack('<5Q',frame)==(before['rip'],before['cs'],before['eflags']|0x10000,before['rsp'],before['ss'])
            continue
        vmcb=exited['vmcb']
        assert after['rip']==labels['vmexit_observation']
        assert struct.unpack_from('<Q',vmcb,0x70)[0]==0x81
        assert struct.unpack_from('<Q',vmcb,0x578)[0]==before['rip']
        assert struct.unpack_from('<Q',vmcb,0x5f8)[0]==MAILBOX
        host,caller=report['segments'][2*index:2*index+2]
        assert (host['first'],host['last'],host['before'])==(base+'_exit',base+'_dispatch',after)
        resume=continues[2+2*index]
        assert host['after']==resume['before'] and host['after']['rip']==labels['response_ready']
        expected_registers=dict(before,rax=status,r8=phase,rip=before['rip']+3)
        assert resume['after']==entry['resumed_state']==expected_registers
        assert caller['before']==expected_registers
        assert (caller['first'],caller['last'])==(base+'_resumed',base+'_next')
        next_state=calls[index+1]['observation']['registers'] if index+1<len(calls) else report['final_registers']
        assert caller['after']==next_state
        assert entry['planned_result']['status']==status and entry['planned_result']['outputs']=={'r8':phase}
        assert not entry['planned_result']['writes']
        previous=list(ledger)
        if status==0:
            ledger[0]=phase
            if op==0:
                ledger[1:7]=[pointer,argument,0,0,0,identifier]
            elif op==4:
                ledger[3]=pointer
            elif op==1:
                ledger[4]=0x75
                ledger[8]=1<<identifier
            elif op==2:
                ledger[7]|=ledger[8]
                ledger[8]=0
                ledger[4]=0
            elif op==3:
                ledger[1:7]=[0]*6
                ledger[8]=0
        elif status==0x1006 or op==6:
            ledger[0]=phase
        for suffix in ('_dispatch','_resumed','_next'):
            assert LEDGER.unpack_from(images[base+suffix]['mailbox'],0x380)==tuple(ledger)
        for suffix in ('_dispatch','_resumed'):
            assert images[base+suffix]['payload']==original['payload']
        for step in (s for s in report['steps'] if s['phase']==host['phase']):
            for write in step['writes_after']:
                address=write['address']
                end=address+len(bytes.fromhex(write['bytes_hex']))
                assert end<=0x70000 or address>=0x80000
                assert end<=0x200000 or address>=0x330000
        transitions.append(dict(operation=op,identifier=identifier,status=status,
                                phase=TmrPhase(phase).name,before=previous,after=list(ledger),
                                allocation_ownership_changes=[]))
    first=images['call0_before']
    for snapshot in images.values():
        assert snapshot['tmr_ram']==first['tmr_ram']
        assert snapshot['paging']==first['paging']
    assert not any(first['tmr_ram'])
    if enabled:
        assert report['final_registers']['rip']==labels['guest_finished']
        assert len(report['segments'])==2*len(calls)
        expected_bitmap={0:2,1:2,2:0,3:0x42}[case['mailbox_case']]
        assert ledger[7]==expected_bitmap and ledger[8]==0
    trace=(p/'qemu-trace.log').read_text()
    assert bool(re.search(r'v=06 e=',trace))==(not enabled)
    return dict(passed=True,vmexits_81=len(calls) if enabled else 0,
                guest_resumptions=len(calls) if enabled else 0,architectural_ud=not enabled,
                transitions=transitions,committed_lab_bitmap=ledger[7],
                physical_snapshots_verified=True,raw_rsp_replayed=True,
                ordinary_mappings_preserved=True,owned_payload_and_unowned_padding_preserved=True,
                native_instruction_credit=0)
