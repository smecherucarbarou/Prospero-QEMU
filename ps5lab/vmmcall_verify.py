"""Offline independent verification of raw RSP exception and VMEXIT evidence."""
import json
from pathlib import Path
import re
import struct
import hashlib
import gzip


def read_json(path):
    return json.loads(path.read_text() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes()))


def decode_registers(reply):
    names=['rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*[f'r{i}' for i in range(8,16)],
           'rip','eflags','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base','cr0','cr2','cr3','cr4','cr8','efer']
    sizes=[8]*17+[4]*7+[8]*9;raw=bytes.fromhex(reply);result={};offset=0
    for name,n in zip(names,sizes):result[name]=int.from_bytes(raw[offset:offset+n],'little');offset+=n
    assert len(raw)>=offset
    return result


def verify_probe(directory):
    p=Path(directory);r=read_json(p/'report.json');t=read_json(p/'gdb-transcript.json')
    assert len(t)%2==0 and not r.get('error')
    pairs=[(a['send'],b['receive']) for a,b in zip(t[::2],t[1::2])]
    assert not any(cmd.startswith(('M','X','P','G','Z0')) for cmd,_ in pairs)
    states=[decode_registers(reply) for cmd,reply in pairs if cmd=='g']
    def observed(at,raw):return (f'm{at:x},{len(raw):x}',raw.hex()) in pairs
    labels=r['labels'];cfg=r['configuration'];trace=(p/'qemu-trace.log').read_text()
    build=read_json(p/'build.json');assert build['labels']==labels
    assert build['configuration']=={k:cfg[k] for k in ('svme','nested','selector')}
    mailbox=bytes.fromhex(r['mailbox_hex']);assert observed(0x60000,mailbox)
    assert bool(struct.unpack_from('<I',mailbox)[0]&4)==cfg['svm']
    if 'setup_fault' in r:
        assert not cfg['svm'] and cfg['svme'] and not cfg['nested']
        before=r['enable_before'];after=r['setup_fault']['after'];raw=bytes.fromhex(r['setup_fault']['frame_hex'])
        assert before in states and after==states[-1] and after['rip']==labels['gp_handler']
        error,ip,cs,flags,rsp,ss=struct.unpack('<6Q',raw)
        assert error==0 and ip==labels['enable_site'] and (cs,rsp,ss)==(before['cs'],before['rsp'],before['ss'])
        assert not after['efer']&0x1000 and observed(after['rsp'],raw)
        assert re.search(r'v=0d e=0000',trace)
        outcome='setup-gp0'
    else:
        obs=r['observation'];before=obs['registers'];after=r['after']
        assert before in states and after==states[-1]
        assert before['rip']==labels['call_site'] and observed(before['rip'],bytes.fromhex('0f01d9'))
        assert before['cr0']&0x80000001==0x80000001 and before['cr4']&0x20 and before['efer']&0x500==0x500
        assert (before['rax'],before['rbx'],before['rcx'],before['rdx'])==(cfg['selector'],1,0x14550000,0x20a0000)
        assert bool(before['efer']&0x1000)==(cfg['svme'] and cfg['svm']) and obs['cpl']==0 and obs['controls']=={k:before[k] for k in ('cr0','cr3','cr4','efer')}
        if cfg['nested']:
            assert after['rip']==labels['host_exit'] and r['outcome']=='vmexit'
            vmcb=bytes.fromhex(r['vmcb_hex']);assert observed(0x68000,vmcb)
            assert struct.unpack_from('<Q',vmcb,0x70)[0]==0x81
            assert struct.unpack_from('<Q',vmcb,0x578)[0]==before['rip']
            assert struct.unpack_from('<Q',vmcb,0x5f8)[0]==before['rax']
            assert struct.unpack_from('<Q',vmcb,0x5d8)[0]==before['rsp']
            for key in ('rbx','rcx','rdx','rsi','rdi','r8'):
                assert after[key]==before[key]
            assert after['rax']==0x68000
            assert struct.unpack_from('<Q',vmcb,0x10)[0]&2
            assert not re.search(r'v=0[6d] e=',trace)
            outcome='intercept-vmexit81'
        else:
            assert after['rip']==labels['ud_handler'] and r['outcome']=='ud'
            raw=bytes.fromhex(r['frame_hex']);assert observed(after['rsp'],raw)
            ip,cs,flags,rsp,ss=struct.unpack('<5Q',raw)
            assert (ip,cs,rsp,ss)==(before['rip'],before['cs'],before['rsp'],before['ss'])
            assert flags==before['eflags']|0x10000
            assert after['rsp']==(before['rsp']&~15)-40
            assert after['eflags']==before['eflags']&~(0x100|0x200|0x10000|0x4000|0x20000)
            for key,value in before.items():
                if key not in ('rip','rsp','eflags'):assert after[key]==value,(key,value,after[key])
            assert re.search(r'v=06 e=0000',trace)
            outcome='ud-no-error-code'
    return dict(passed=True,outcome=outcome,raw_rsp_replayed=True,register_writes=False,
                fault_instruction_retired=False,sony_bytes_loaded=False,handler_instructions_executed=0)


def verify_sony_observation(obs,state,memory,steps,observed,run):
    assert obs['schema']=='vmmcall-observation-v1' and obs['origin']=='original-Sony-Globe-7.00'
    assert obs['registers']==state and obs['controls']=={k:state[k] for k in ('cr0','cr3','cr4','efer')}
    assert obs['cpl']==state['cs']&3 and obs['rflags']==state['eflags']
    assert obs['register_arguments']=={k:state[k] for k in ('rax','rbx','rcx','rdx','rsi','rdi',*[f'r{i}' for i in range(8,16)])}
    assert obs['instruction']==dict(rip=state['rip'],bytes_hex='0f01d9')
    assert observed(state['rip'],bytes.fromhex('0f01d9'))
    assert not obs['instruction_attempted'] and not obs['retired'] and not obs['service_contract_known']
    assert obs['virtualization']['efer_svme']==bool(state['efer']&0x1000)
    assert obs['virtualization']['expected_architectural_exception']==6 and not state['efer']&0x1000
    a=obs['argument_memory'];assert (a['numeric_start'],a['numeric_length'],a['numeric_end'])==(state['rcx'],state['rdx'],state['rcx']+state['rdx'])
    expected=[(max(r['pa'],state['rcx']),min(r['pa']+r['size'],state['rcx']+state['rdx']),r)
              for r in memory.pmap_regions if r['pa']<state['rcx']+state['rdx'] and state['rcx']<r['pa']+r['size']]
    assert [(x['start'],x['end'],x['owner']) for x in a['owned_physical_intersections']]==expected
    covered=[]
    for item in a['owned_physical_intersections']:
        owner=item['owner'];assert owner in memory.pmap_regions
        buffer=memory.buffers[memory.pmap_regions.index(owner)]
        start=max(owner['pa'],state['rcx']);end=min(owner['pa']+owner['size'],state['rcx']+state['rdx'])
        assert (item['start'],item['end'])==(start,end)
        assert hashlib.sha256(buffer[start-owner['pa']:end-owner['pa']]).hexdigest()==item['modeled_bytes_sha256']
        covered.append((start,end))
        for sample in item['samples']:
            raw=bytes.fromhex(sample['bytes_hex']);at=sample['pa']
            assert start<=at<at+len(raw)<=end
            assert Path(sample['path']).read_bytes()==raw==buffer[at-owner['pa']:at-owner['pa']+len(raw)]
            assert hashlib.sha256(raw).hexdigest()==sample['sha256']
    gaps=[];cursor=state['rcx']
    for start,end in sorted(covered):
        if cursor<start:gaps.append(dict(start=cursor,end=start))
        cursor=max(cursor,end)
    if cursor<state['rcx']+state['rdx']:gaps.append(dict(start=cursor,end=state['rcx']+state['rdx']))
    assert gaps==a['unowned_intervals_not_read']
    for frame in obs['frame_chain']:
        if 'bytes_hex' not in frame:continue
        raw=bytes.fromhex(frame['bytes_hex']);assert observed(frame['frame_pointer'],raw)
        assert raw==memory.read(frame['frame_pointer'],16)
        if frame['reliable']:
            assert any(s['rip']==frame['verified_call_rip'] and s['mnemonic']=='call'
                       and s['rip']+len(bytes.fromhex(s['bytes_hex']))==frame['return_rip'] for s in steps)
    from .paging_harness import diagnose
    regions=[(r['pa'],b) for r,b in zip(memory.pmap_regions,memory.buffers)]
    for key,at in [('rcx_as_linear',state['rcx']),('rdx_as_linear',state['rdx'])]:
        assert a[key]==diagnose(regions,state,40,at,1,supervisor_only=True)
    for key in ('rax','rbx','rcx','rdx','rip','cr0','cr3','cr4','efer'):
        match=re.search(r'\b'+key.upper()+r'=\s*([0-9a-fA-F]+)',obs['hmp_registers'])
        assert match and int(match[1],16)==state[key]
    qmp=read_json(Path(run)/'qmp.json')
    assert any(event.get('return')==obs['hmp_registers'] for event in qmp)
    for item in obs.get('referenced_kernel_memory',[]):
        raw=bytes.fromhex(item['bytes_hex']);at=item['va']
        assert observed(at,raw) and raw==memory.read(at,len(raw))
        assert item['walk']==diagnose(regions,state,40,at,len(raw),supervisor_only=True)
    if obs['return_path'].get('original_next_bytes_hex'):
        raw=bytes.fromhex(obs['return_path']['original_next_bytes_hex'])
        assert observed(state['rip']+3,raw) and raw==memory.read(state['rip']+3,len(raw))==bytes.fromhex('5b5dc3')
    assert obs['instruction_fetch']==diagnose(regions,state,40,state['rip'],3,access='execute',supervisor_only=True)
    return dict(passed=True,raw_rsp_and_physical_samples_checked=True,service_semantics_inferred=False,
                selector_hex=hex(state['rax']),exception_executed=False)
