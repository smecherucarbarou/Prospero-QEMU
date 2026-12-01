"""Independent physical postconditions plus the existing raw RSP effect replay."""
from dataclasses import asdict
import json
from pathlib import Path
import re
import struct
from ..vmmcall_hle_verify import read
from .controller import memory_contract
from .descriptor import DESCRIPTOR,COMMITTED,Descriptor32,ERR_TRANSACTION
from .dispatcher import Dispatcher
from .services import laboratory_registry,CAPABILITIES,MEMORY_FILL
from .state import GuestState
from .verify import verify_raw,verify_scalar_segments


def verify_descriptor_capture(directory):
    p=Path(directory);r=json.loads(read(p/'report.json'));labels=r['manifest']['labels'];case=r['manifest']['case']
    exchanges,states,images,observed,events=verify_raw(p,r)
    assert r['schema']=='experimental-hv-descriptor-v1' and case['descriptor_lab']
    assert r['ownership']==[asdict(x) for x in memory_contract().regions]
    continuations=[x for x in events if x['mode']=='c']
    assert continuations[0]['after']==r['calls'][0]['observation']['registers']
    assert len(continuations)==1+(2*len(r['calls']) if case['enabled'] else 1)
    steps=r['steps']
    verify_scalar_segments(r,images)
    trace=(p/'qemu-trace.log').read_text()
    assert len(r['calls'])==(len(case['calls']) if case['enabled'] else 1)
    committed=0;rolledback=0
    for index,entry in enumerate(r['calls']):
        prefix=f'call{index}';before=entry['observation']['registers'];after=entry['after_call'];c=entry['request']
        assert c==case['calls'][index]
        assert before in states and after in states and before['rip']==labels['call_site']
        assert entry['observation']['instruction']==dict(rip=before['rip'],bytes_hex='0f01d9')
        assert observed(before['rip'],bytes.fromhex('0f01d9'))
        assert (before['rax'],before['rbx'],before['rcx'],before['rdx'],before['rsi'])==(c['selector'],1,
            c['target'] if c['selector']==MEMORY_FILL else c['pointer'],c['length'] if c['selector']==MEMORY_FILL else c['mode'],c['value'])
        original=images[prefix+'_before'];exited=images[prefix+'_exit']
        exit_event=continuations[1+2*index]
        assert exit_event['before']==before and exit_event['after']==after
        if not case['enabled']:
            assert after['rip']==labels['ud_handler'] and not steps
            frame=bytes.fromhex(entry['fault_frame_hex']);assert observed(after['rsp'],frame)
            ip,cs,flags,sp,ss=struct.unpack('<5Q',frame)
            assert (ip,cs,sp,ss)==(before['rip'],before['cs'],before['rsp'],before['ss']) and flags==before['eflags']|0x10000
            assert re.search(r'v=06 e=0000',trace) and original['payload']==images['final']['payload']
            continue
        assert struct.unpack_from('<Q',exited['vmcb'],0x70)[0]==0x81 and after['rip']==labels['vmexit_observation']
        assert struct.unpack_from('<Q',exited['vmcb'],0x578)[0]==before['rip']
        assert struct.unpack_from('<Q',exited['vmcb'],0x5f8)[0]==before['rax']
        memory=memory_contract(lambda a,n:original['payload'][a-0x70000:a-0x70000+n])
        state=GuestState(before,0x81,bytes.fromhex('0f01d9'),labels['call_site'])
        result=Dispatcher(laboratory_registry(descriptors=True),enabled=True).dispatch(state,memory)
        assert entry['planned_result']==json.loads(json.dumps(asdict(result)))
        assert entry['resumed_state']==state.apply(result) and entry['resumed_state'] in states
        resume_event=continuations[2+2*index]
        assert resume_event['before']==entry['decision_state'] and resume_event['after']==entry['resumed_state']
        resumed=images[prefix+'_resumed'];dispatched=images[entry['dispatch_snapshot']]
        expected=bytearray(original['payload'])
        # Independent physical expectation, not the service's write plan.
        ledger=original['mailbox'][0x300:0x320]
        if c['selector']==DESCRIPTOR and result.status==0:
            raw=original['payload'][c['pointer']-0x70000:c['pointer']-0x70000+32]
            d=Descriptor32.parse(raw)
            assert d.serialize()==raw and d.opaque0c==c['opaque0c']
            expected[d.word10-0x70000:d.word10-0x70000+d.word18]=bytes([c['value']])*d.word18
            struct.pack_into('<I',expected,c['pointer']-0x70000+4,COMMITTED)
            active,count,old_at,old_size=struct.unpack('<4Q',ledger);assert active==0
            ledger=struct.pack('<4Q',0,count+1,d.word10,d.word18);committed+=1
        elif c['selector']==MEMORY_FILL and result.status==0:
            expected[c['target']-0x70000:c['target']-0x70000+c['length']]=bytes([c['value']])*c['length']
        if result.status==ERR_TRANSACTION:
            phases=entry['transaction_phases'];staged=images[phases['staged']];restored=images[phases['rolledback']]
            staged_expected=bytearray(original['payload'])
            staged_expected[c['target']-0x70000:c['target']-0x70000+c['length']]=bytes([c['value']])*c['length']
            assert staged['payload']==staged_expected and staged['payload']!=original['payload']
            assert struct.unpack_from('<Q',staged['mailbox'],0x300)[0]==1
            assert restored['payload']==original['payload'] and restored['mailbox'][0x300:0x320]==ledger
            rolledback+=1
        assert dispatched['payload']==resumed['payload']==expected
        assert dispatched['mailbox'][0x300:0x320]==resumed['mailbox'][0x300:0x320]==ledger
        # VMRUN cannot change our service payload or private ledger.
        at=0x100+index*32
        assert struct.unpack_from('<2Q',images[prefix+'_next']['mailbox'],at)==(result.status,entry['resumed_state']['r8'])
        # Rejections must never have touched payload or transaction ledger, even transiently.
        if result.status not in (0,ERR_TRANSACTION):
            assert not entry.get('transaction_phases')
            for s in steps:
                if not s['phase'].startswith(prefix+'_host'):continue
                for w in s['writes_after']:
                    address=w['address'];end=address+len(bytes.fromhex(w['bytes_hex']))
                    assert not (address<0x80000 and end>0x70000) and not (address<0x60320 and end>0x60300)
        assert not re.search(r'v=0[6d] e=',trace)
    if case['enabled']:assert r['final_registers']['rip']==labels['guest_finished']
    return dict(passed=True,actual_vmexit_81=case['enabled'],guest_resumed=case['enabled'],calls=len(r['calls']),
        committed_descriptors=committed,verified_live_rollbacks=rolledback,physical_snapshots_verified=True,
        raw_rsp_replayed=True,ownership_preserved=True,original_sony_service=False,native_instruction_credit=0)
