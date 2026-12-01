"""Independent replay of raw RSP scalar effects, SVM boundaries and service memory."""
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import re
import struct
from ..globe_handoff_probe import decoder
from ..vmmcall_hle_verify import read
from ..vmmcall_verify import decode_registers
from ..pmap_batch import difference
from ..x86_effects import verify
from .controller import memory_contract
from .dispatcher import Dispatcher
from .services import laboratory_registry
from .state import GuestState


def verify_raw(directory,r):
    p=Path(directory);m=r['manifest'];labels=m['labels'];case=m['case']
    assert not r.get('error') and not r['sony_bytes_loaded'] and not r['sony_service_implemented'] and r['native_instruction_credit']==0
    raw=read(p/'kernel.bin');assert hashlib.sha256(raw).hexdigest()==m['image_sha256']['kernel']
    transcript=json.loads(read(p/'gdb-transcript.json'));assert len(transcript)%2==0
    exchanges=[(a['send'],b['receive']) for a,b in zip(transcript[::2],transcript[1::2])]
    assert not any(cmd.startswith(('M','X','P','G','Z0')) for cmd,_ in exchanges)
    events=[];states=[];pending=None;last=None
    for n,(cmd,reply) in enumerate(exchanges):
        if cmd in ('s','c'):
            assert pending is None and reply.startswith(('T05','S05'));pending=(cmd,last,n)
        elif cmd=='g':
            state=decode_registers(reply);states.append(state)
            if pending:
                mode,before,start=pending;events.append(dict(mode=mode,before=before,after=state,start=start,end=n));pending=None
            last=state
    assert pending is None
    def observed(at,data,start=-1,end=None):return any(cmd==f'm{at:x},{len(data):x}' and reply==data.hex() for cmd,reply in exchanges[start+1:end])
    steps=r['steps'];pairs=[e for e in events if e['mode']=='s'];assert len(pairs)==len(steps)==r['verified_authored_steps']
    md=decoder()
    for index,(s,event) in enumerate(zip(steps,pairs)):
        assert s['before']==event['before'] and s['after']==event['after']
        offset=s['rip']-m['kernel_va'];i=next(md.disasm(raw[offset:offset+15],s['rip'],count=1))
        assert i.bytes.hex()==s['bytes_hex']
        start=pairs[index-1]['end'] if index else -1
        assert observed(i.address,bytes(i.bytes),start,event['start'])
        reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in s['reads']}
        for (at,n),data in reads.items():assert observed(at,data,start,event['start'])
        verify(i,s['before'],s['after'],lambda a,n:reads[(a,n)],s['writes_after'])
        for w in s['writes_after']:assert observed(w['address'],bytes.fromhex(w['bytes_hex']),event['end'],pairs[index+1]['start'] if index+1<len(pairs) else None)
    images={}
    for phase,saved in r['snapshots'].items():
        images[phase]={}
        for item in saved:
            data=read(p/Path(item['path']).name);assert len(data)==item['size'] and hashlib.sha256(data).hexdigest()==item['sha256']
            images[phase][item['role']]=data
    phases=list(images)
    for first,last in zip(phases,phases[1:]):
        edits=[]
        for a in r['snapshots'][first]:edits.extend(dict(role=a['role'],**e) for e in difference(a['pa'],images[first][a['role']],images[last][a['role']]))
        assert edits==r['memory_differences'][first+'->'+last]
    return exchanges,states,images,observed,events


def verify_scalar_segments(report, images):
    """Rebuild each segment's captured physical memory from replayed writes."""
    steps = report['steps']
    covered = []
    for segment in report['segments']:
        selected = [step for step in steps if step['phase'] == segment['phase']]
        covered.extend(selected)
        assert selected and selected[0]['before'] == segment['before']
        assert selected[-1]['after'] == segment['after']
        for before, after in zip(selected, selected[1:]):
            assert before['after'] == after['before']
        first = segment['first']
        model = {role: bytearray(data) for role, data in images[first].items()}
        for step in selected:
            for write in step['writes_after']:
                address = write['address']
                data = bytes.fromhex(write['bytes_hex'])
                region = next(item for item in report['snapshots'][first]
                              if item['pa'] <= address and address + len(data) <= item['pa'] + item['size'])
                offset = address - region['pa']
                model[region['role']][offset:offset + len(data)] = data
        assert model == images[segment['last']]
    assert covered == steps


def verify_capture(directory):
    p=Path(directory);r=json.loads(read(p/'report.json'))
    if r['schema']=='experimental-hv-tmr-v1':
        from .tmr_verify import verify_tmr_capture
        return verify_tmr_capture(directory)
    if r['schema']=='experimental-hv-descriptor-v1':
        from .descriptor_verify import verify_descriptor_capture
        return verify_descriptor_capture(directory)
    if r['schema']=='experimental-hv-mailbox-v1':
        from .mailbox_verify import verify_mailbox_capture
        return verify_mailbox_capture(directory)
    m=r['manifest'];labels=m['labels'];case=m['case'];steps=r['steps']
    exchanges,states,images,observed,events=verify_raw(directory,r)
    before=r['observation']['registers'];after=r['after_call']
    assert before in states and after in states and before['rip']==labels['call_site']
    assert r['observation']['instruction']==dict(rip=before['rip'],bytes_hex='0f01d9')
    assert observed(before['rip'],bytes.fromhex('0f01d9'))
    assert (before['rax'],before['rbx'],before['rcx'],before['rdx'],before['rsi'])==(case['selector'],case['abi'],case['address'],case['length'],case['value'])
    trace=(p/'qemu-trace.log').read_text()
    if not case['enabled']:
        assert r['outcome']=='architectural-ud' and not steps and after['rip']==labels['ud_handler']
        frame=bytes.fromhex(r['fault_frame_hex']);assert observed(after['rsp'],frame)
        ip,cs,flags,sp,ss=struct.unpack('<5Q',frame)
        assert (ip,cs,sp,ss)==(before['rip'],before['cs'],before['rsp'],before['ss']) and flags==before['eflags']|0x10000
        assert re.search(r'v=06 e=0000',trace)
    else:
        vmcb=images['after_call']['vmcb'];assert struct.unpack_from('<Q',vmcb,0x70)[0]==0x81
        assert struct.unpack_from('<Q',vmcb,0x578)[0]==before['rip'] and struct.unpack_from('<Q',vmcb,0x5f8)[0]==before['rax']
        assert after['rip']==labels['vmexit_observation'] and not re.search(r'v=0[6d] e=',trace)
        state=GuestState(before,0x81,bytes.fromhex('0f01d9'),labels['call_site'])
        expected=Dispatcher(laboratory_registry(),enabled=True).dispatch(state,memory_contract())
        # JSON tuples are arrays; round trip canonicalizes the explicit result type.
        assert r['planned_result']==json.loads(json.dumps(asdict(expected)))
        assert r['outcome']==expected.outcome.value and r['resumed_state']==state.apply(expected)
        assert r['resumed_state'] in states and r['final_registers']['rip']==labels['guest_finished']
        for phase,before_phase,after_phase,begin,end in [
            ('executed-hv-dispatch','after_call','after_dispatch',after,r['decision_state']),
            ('executed-lab-caller','after_resume','final',r['resumed_state'],r['final_registers'])]:
            selected=[s for s in steps if s['phase']==phase]
            assert selected and selected[0]['before']==begin and selected[-1]['after']==end
            for a,b in zip(selected,selected[1:]):assert a['after']==b['before']
            model={k:bytearray(v) for k,v in images[before_phase].items()}
            for s in selected:
                for w in s['writes_after']:
                    at=w['address'];data=bytes.fromhex(w['bytes_hex'])
                    region=next(x for x in r['snapshots'][before_phase] if x['pa']<=at and at+len(data)<=x['pa']+x['size'])
                    off=at-region['pa'];model[region['role']][off:off+len(data)]=data
            assert model==images[after_phase]
        # Service memory postcondition is independent of the scalar effect replay.
        payload=bytearray(images['before_call']['payload'])
        for write in expected.writes:
            data=bytes.fromhex(write['bytes_hex']);at=write['address'];memory_contract().validate(at,len(data),write=True)
            payload[at-0x70000:at-0x70000+len(data)]=data
        assert payload==images['final']['payload']
        result=bytes.fromhex(r['result_hex']);assert observed(0x60100,result) and result==images['final']['mailbox'][0x100:0x120]
        status,caps,success,error=struct.unpack_from('<2Q2I',result)
        assert (status,caps)==(expected.status,r['resumed_state']['r8'])
        assert (success,error)==((1,0) if expected.status==0 else (0,1))
    return dict(passed=True,actual_vmexit_81=case['enabled'],executed_host_dispatch=case['enabled'],
        guest_resumed=case['enabled'],service_outcome=r['outcome'],all_unaffected_registers_preserved=case['enabled'],
        exact_service_memory_postcondition=True,raw_rsp_replayed=True,verified_authored_steps=len(steps),native_instruction_credit=0)
