"""Read-only, opt-in VMMCALL diagnostics. No platform service implementation."""
import hashlib
import struct

from .harness import write_json
from .native_cr3_lab import physical_regions
from .paging_harness import diagnose
from .x86_effects import Dependency


def cpu_observation(remote,session,state,*,origin,virtualization):
    raw=remote.memory(state['rip'],3)
    if raw!=bytes.fromhex('0f01d9'):raise ValueError('VMMCALL observation bytes differ')
    if remote.architectural_registers()!=state:raise ValueError('VMMCALL snapshot CPU moved')
    return dict(schema='vmmcall-observation-v1',origin=origin,instruction=dict(rip=state['rip'],bytes_hex=raw.hex()),
        registers=dict(state),cpl=state['cs']&3,rflags=state['eflags'],
        controls={k:state[k] for k in ('cr0','cr3','cr4','efer')},
        virtualization=dict(efer_svme=bool(state['efer']&0x1000),**virtualization),
        hmp_registers=session.qmp('human-monitor-command',{'command-line':'info registers'}),
        instruction_attempted=False,retired=False,service_contract_known=False,
        register_arguments={k:state[k] for k in ('rax','rbx','rcx','rdx','rsi','rdi',*[f'r{i}' for i in range(8,16)])})


def inspect_sony(remote,session,run,state,memory,system,steps):
    profile=system['_cpuid']
    features=profile.get((0x80000001,0),[0]*4)
    obs=cpu_observation(remote,session,state,origin='original-Sony-Globe-7.00',
        virtualization=dict(cpuid_svm=bool(features[2]&4),accelerator='tcg',
            svm_leaf=list(profile.get((0x8000000a,0),[0]*4)),
            nested_guest_state='not exported by the RSP core ABI; no synthetic VMCB supplied',
            vm_cr_state='not captured; no MSR read injected into Sony execution',
            expected_architectural_exception=6 if not state['efer']&0x1000 else None,
            exception_executed=False))
    regions=physical_regions(memory)
    def walk(va,size,access='read'):
        return diagnose(regions,state,40,va,size,access=access,supervisor_only=True)
    obs['instruction_fetch']=walk(state['rip'],3,'execute')
    # Numeric arguments are recorded both ways. Their interpretation as PA/size
    # is a candidate supported by the caller, not an authenticated service ABI.
    start,length=state['rcx'],state['rdx'];end=start+length
    candidates=[];covered=[]
    for region,buffer in zip(memory.pmap_regions,memory.buffers):
        a=max(start,region['pa']);b=min(end,region['pa']+region['size'])
        if a>=b:continue
        samples=[]
        for at in sorted({a,max(a,b-64)}):
            size=min(64,b-at);path=run/f'vmmcall-argument-{at:08x}.bin'
            session.qmp('pmemsave',dict(val=at,size=size,filename=str(path)))
            raw=path.read_bytes()
            if raw!=buffer[at-region['pa']:at-region['pa']+size]:raise ValueError('Argument physical sample differs')
            samples.append(dict(pa=at,path=str(path),bytes_hex=raw.hex(),sha256=hashlib.sha256(raw).hexdigest()))
        candidates.append(dict(start=a,end=b,owner=region,samples=samples,
            modeled_bytes_sha256=hashlib.sha256(buffer[a-region['pa']:b-region['pa']]).hexdigest()))
        covered.append((a,b))
    gaps=[];cursor=start
    for a,b in sorted(covered):
        if cursor<a:gaps.append(dict(start=cursor,end=a))
        cursor=max(cursor,b)
    if cursor<end:gaps.append(dict(start=cursor,end=end))
    obs['argument_memory']=dict(numeric_start=start,numeric_length=length,numeric_end=end,
        semantics='candidate physical interval; service interpretation unverified',
        rcx_as_linear=walk(start,1),rdx_as_linear=walk(length,1),
        owned_physical_intersections=candidates,unowned_intervals_not_read=gaps)
    # RBP frames are accepted only if a retired CALL proves each return address.
    frames=[];fp=state['rbp'];seen=set()
    for _ in range(8):
        if fp in seen or fp%8:break
        seen.add(fp)
        try:
            memory.check(fp,16)
            if not walk(fp,16)['allowed']:break
            raw=remote.memory(fp,16)
            if raw!=memory.read(fp,16):raise ValueError('Frame differs from verified stack')
            parent,ret=struct.unpack('<2Q',raw)
            call=next((s for s in reversed(steps) if s['mnemonic']=='call' and s['rip']+len(bytes.fromhex(s['bytes_hex']))==ret),None)
            frames.append(dict(frame_pointer=fp,bytes_hex=raw.hex(),parent_frame=parent,return_rip=ret,
                verified_call_rip=None if call is None else call['rip'],reliable=call is not None))
            if parent<=fp:break
            fp=parent
        except Dependency as exc:
            frames.append(dict(frame_pointer=fp,unavailable=str(exc)));break
    obs['frame_chain']=frames
    obs['referenced_kernel_memory']=[]
    for role,at,size in [('native pending-operation record',state['r8'],40),
                         ('caller global copied to its stack frame',state['r13'],8),
                         ('current verified kernel stack',state['rsp'],128)]:
        memory.check(at,size)
        result=walk(at,size)
        if not result['allowed']:raise ValueError('Referenced original kernel memory is not translated')
        raw=remote.memory(at,size)
        if raw!=memory.read(at,size):raise ValueError('Referenced kernel memory differs from model')
        obs['referenced_kernel_memory'].append(dict(role=role,va=at,bytes_hex=raw.hex(),walk=result))
    obs['recent_original_path']=[{k:s[k] for k in ('rip','bytes_hex','mnemonic','operands')} for s in steps[-60:]]
    obs['exception_delivery_dependencies']={name:walk(va,n,kind) for name,va,n,kind in
        [('ud_gate',system['idt_base']+6*16,16,'read'),('fault_stack',(state['rsp']&~15)-40,40,'write')]}
    obs['return_path']=dict(next_rip=state['rip']+3,
        original_next_bytes_hex=remote.memory(state['rip']+3,3).hex(),
        wrapper='pop RBX; pop RBP; RET; caller tests EAX==0',
        return_value_semantics='EAX zero selects success branch in native caller; actual service result unknown',
        side_effects='Unverified; caller also performs a subsequent descriptor operation after zero return')
    if remote.architectural_registers()!=state:raise ValueError('Read-only VMMCALL observation changed state')
    write_json(run/'vmmcall-observation.json',obs)
    return obs
