"""Offline replay of authored HLE effects and captured SVM boundary states."""
import gzip
import hashlib
import json
from pathlib import Path
import re
import struct

from .globe_handoff_probe import decoder
from .pmap_batch import difference
from .vmmcall_verify import decode_registers
from .x86_effects import verify


def read(path):
    return path.read_bytes() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes())


def verify_capture(directory):
    p=Path(directory);r=json.loads(read(p/'report.json'));m=r['manifest'];labels=m['labels'];cfg=m['config']
    assert not r.get('error') and r['native_instruction_credit']==0 and not r['sony_bytes_loaded']
    assert not r['tmr_mapping_completed'] and not r['psp_state_created'] and not r['security_authorization_created']
    assert cfg['classification']=='synthetic-research-only' and cfg['backend']=='authored-svm-guest-only'
    raw=read(p/'kernel.bin');assert hashlib.sha256(raw).hexdigest()==m['image_sha256']['kernel']
    transcript=json.loads(read(p/'gdb-transcript.json'));assert len(transcript)%2==0
    exchanges=[(a['send'],b['receive']) for a,b in zip(transcript[::2],transcript[1::2])]
    assert not any(cmd.startswith(('M','X','P','G','Z0')) for cmd,_ in exchanges)
    states=[];events=[];pending=None;last=None
    for n,(cmd,reply) in enumerate(exchanges):
        if cmd in ('s','c'):
            assert pending is None and reply.startswith(('T05','S05'));pending=(cmd,last,n)
        elif cmd=='g':
            state=decode_registers(reply);states.append(state)
            if pending:
                command,before,start=pending;events.append(dict(command=command,before=before,after=state,start=start,end=n));pending=None
            last=state
    assert pending is None
    def observed(at,data,start=-1,end=None):
        return any(cmd==f'm{at:x},{len(data):x}' and reply==data.hex() for cmd,reply in exchanges[start+1:end])
    md=decoder();stepped=[e for e in events if e['command']=='s']
    assert len(stepped)==len(r['steps'])==r['verified_synthetic_instruction_count']
    for index,(step,event) in enumerate(zip(r['steps'],stepped)):
        assert step['before']==event['before'] and step['after']==event['after']
        i=next(md.disasm(raw[step['rip']-m['kernel_va']:],step['rip'],count=1))
        assert i.bytes.hex()==step['bytes_hex'] and observed(i.address,bytes(i.bytes),stepped[index-1]['end'] if index else -1,event['start'])
        reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
        for (at,n),value in reads.items():assert observed(at,value,stepped[index-1]['end'] if index else -1,event['start'])
        effect=verify(i,step['before'],step['after'],lambda a,n:reads[(a,n)],step['writes_after'])
        for w in step['writes_after']:
            assert observed(w['address'],bytes.fromhex(w['bytes_hex']),event['end'],stepped[index+1]['start'] if index+1<len(stepped) else None)
        assert step['retired'] and step['classification']=='authored-synthetic-instruction'
    images={}
    for phase,saved in r['snapshots'].items():
        images[phase]={}
        for item in saved:
            # Archive files live beside the report; original run paths remain in metadata.
            path=p/Path(item['path']).name;payload=read(path)
            assert len(payload)==item['size'] and hashlib.sha256(payload).hexdigest()==item['sha256']
            images[phase][item['role']]=payload
    phases=list(images)
    for first,last in zip(phases,phases[1:]):
        edits=[]
        for item in r['snapshots'][first]:
            edits.extend(dict(role=item['role'],**e) for e in difference(item['pa'],images[first][item['role']],images[last][item['role']]))
        assert edits==r['memory_differences'][first+'->'+last]
    assert all(im['payload']==bytes([0xa7])*0x10000 for im in images.values())
    before=r['observation']['registers'];after=r['after_call'];assert before in states and after in states
    actual=labels['unexpected_site'] if m['bad_site'] else labels['call_site']
    assert before['rip']==actual and before['rax']==0x14+int(m['bad_selector'])
    assert observed(actual,bytes.fromhex('0f01d9'))
    assert (before['rbx'],before['rcx'],before['rdx'])==(1,0x70000,0x10000)
    assert r['observation']['instruction']==dict(rip=actual,bytes_hex='0f01d9')
    assert r['observation']['controls']=={k:before[k] for k in ('cr0','cr3','cr4','efer')}
    assert r['calling_function']==labels['test_wrapper']
    assert r['referenced_memory']['physical']==0x70000 and r['referenced_memory']['size']==0x10000
    assert r['observation']['instruction_attempted'] and not r['observation']['retired']
    trace=(p/'qemu-trace.log').read_text()
    if not cfg['enabled']:
        assert r['decision'] is None and r['outcome']=='architectural-ud'
        assert after['rip']==labels['ud_handler'] and not r['steps']
        frame=bytes.fromhex(r['fault_frame_hex']);assert observed(after['rsp'],frame)
        ip,cs,flags,sp,ss=struct.unpack('<5Q',frame)
        assert (ip,cs,sp,ss)==(actual,before['cs'],before['rsp'],before['ss']) and flags==before['eflags']|0x10000
        assert after['rsp']==(before['rsp']&~15)-40 and re.search(r'v=06 e=0000',trace)
        for key,value in before.items():
            if key not in ('rip','rsp','eflags'):assert after[key]==value
    else:
        if r['outcome']=='rejected':
            assert r['decision']['action']=='reject-unexpected-call' and r['decision']['native_retirement_credit']==0
        else:
            decision=r['decision']
            assert decision['response']==m['response'] and decision['classification']=='synthetic-research-only'
            assert decision['native_retirement_credit']==0 and not decision['authenticated_service']
            assert not decision['tmr_mapping_completed'] and not decision['psp_authorization_created']
        vmcb=images['after_call']['vmcb']
        assert after['rip']==labels['vmexit_observation'] and struct.unpack_from('<Q',vmcb,0x70)[0]==0x81
        assert struct.unpack_from('<Q',vmcb,0x578)[0]==actual and struct.unpack_from('<Q',vmcb,0x5f8)[0]==before['rax']
        assert not re.search(r'v=0[6d] e=',trace)
        host=[s for s in r['steps'] if s['phase']=='synthetic-host-decision']
        assert host[0]['before']==after and host[-1]['after']==r['host_decision_state']
        for a,b in zip(host,host[1:]):assert a['after']==b['before']
        # Only the two declared VMCB fields may be written by the synthetic host.
        writes=[w for s in host for w in s['writes_after']]
        if r['outcome'] in ('unsupported-service','rejected'):
            assert not writes and 'resumed_state' not in r
            assert images['after_call']==images['after_decision']==images['final']
            assert r['host_decision_state']['rip']==labels['rejected' if r['outcome']=='rejected' else 'unsupported']
            if r['outcome']=='rejected':assert m['bad_site'] or m['bad_selector']
            else:assert m['response']=='unsupported-service'
            if r['outcome']=='unsupported-service':assert r['decision']['return_rax'] is None
        else:
            assert r['outcome']==m['response'] and not m['bad_site'] and not m['bad_selector']
            value=0 if r['outcome']=='synthetic-success' else 22
            assert writes==[dict(address=0x685f8,bytes_hex=value.to_bytes(8,'little').hex()),
                            dict(address=0x68578,bytes_hex=(actual+3).to_bytes(8,'little').hex())]
            assert r['resumed_state']==dict(before,rax=value,rip=actual+3)
            assert r['decision']['return_rax']==value and not r['decision']['tmr_mapping_completed']
            guest=[s for s in r['steps'] if s['phase']=='synthetic-caller-continuation']
            assert guest[0]['before']==r['resumed_state'] and guest[-1]['after']==r['final_registers']
            assert r['final_registers']['rip']==labels['guest_finished']
            for a,b in zip(guest,guest[1:]):assert a['after']==b['before']
            for phase,steps in [('after_call',host),('after_resume',guest)]:
                model={k:bytearray(v) for k,v in images[phase].items()}
                for s in steps:
                    for w in s['writes_after']:
                        at=w['address'];payload=bytes.fromhex(w['bytes_hex'])
                        region=next(x for x in r['snapshots'][phase] if x['pa']<=at and at+len(payload)<=x['pa']+x['size'])
                        off=at-region['pa'];model[region['role']][off:off+len(payload)]=payload
                assert model==images['after_decision' if phase=='after_call' else 'final']
    result=bytes.fromhex(r['result_hex']);assert observed(0x60100,result)
    assert result==images['final']['mailbox'][0x100:0x130]
    expected=bytearray(0x30)
    if r['outcome']=='synthetic-success':
        struct.pack_into('<I',expected,4,1);struct.pack_into('<2I2Q',expected,0x10,0x20,1,0x70000,0x10000)
    elif r['outcome']=='synthetic-error':struct.pack_into('<I',expected,0,22);struct.pack_into('<I',expected,8,1)
    assert result==expected and struct.unpack_from('<I',result,12)[0]==0
    return dict(passed=True,outcome=r['outcome'],native_instruction_credit=0,
        independently_verified_synthetic_steps=len(stepped),raw_rsp_replayed=True,all_recorded_physical_deltas_checked=True,
        payload_unchanged=True,psp_or_tmr_completion_verified=False)
