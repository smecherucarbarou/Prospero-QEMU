"""Extend the existing execution controller with original descriptor fixtures."""
from dataclasses import asdict
import shutil
import struct
from ..harness import new_run,write_json,sha256
from ..vmmcall_observer import cpu_observation
from .controller import build,memory_contract
from .execution import Execution
from .state import GuestState
from .dispatcher import Dispatcher
from .services import laboratory_registry,CAPABILITIES,MEMORY_FILL
from .descriptor import DESCRIPTOR,Descriptor32


def request(**changes):
    return dict(selector=DESCRIPTOR,pointer=0x70000,size=32,word04=0,word08=1,opaque0c=0xdecafbad,
        target=0x70080,length=16,mode=0,value=0x5a)|changes


CASES={
    'valid':[request()],
    'valid-repeat':[request()],
    'valid-maximum':[request(length=256)],
    'valid-last-byte':[request(target=0x70fff,length=1)],
    'misaligned':[request(pointer=0x70001)],
    'descriptor-readonly':[request(pointer=0x71000)],
    'descriptor-unowned':[request(pointer=0x72000)],
    'target-readonly':[request(target=0x71080)],
    'target-unowned':[request(target=0x72080)],
    'cross-boundary':[request(target=0x70ff8)],
    'overflow':[request(target=0xfffffffffffffff0,length=32)],
    'zero-length':[request(length=0)],
    'oversize':[request(length=257)],
    'bad-size':[request(size=31)],
    'bad-status':[request(word04=1)],
    'alias':[request(target=0x70010)],
    'unsupported-operation':[request(word08=2)],
    'bad-mode':[request(mode=2)],
    'bad-byte':[request(value=256)],
    'rollback':[request(mode=1)],
    'multiple':[request(selector=CAPABILITIES),request(),request(mode=1,value=0x99),
                request(selector=MEMORY_FILL,target=0x70090,length=8,value=0x3c)],
    'sony-unsupported':[request(selector=0x14)],
    'sony-rollback-unsupported':[request(selector=0x15)],
}


def guest_requests(calls):
    """NASM generated from independently specified inputs, never expected outputs."""
    if not 1<=len(calls)<=4:raise ValueError('Fixture accepts one to four bounded requests')
    lines=['; Authored laboratory guest requests; no Sony bytes.']
    for index,c in enumerate(calls):
        if c['selector']==DESCRIPTOR:
            d=Descriptor32(c['size'],c['word04'],c['word08'],c['opaque0c'],c['target'],c['length'])
            for offset in range(0,32,8):
                value=int.from_bytes(d.serialize()[offset:offset+8],'little')
                lines += [f'mov rax,{value:#x}',f'mov qword [{c["pointer"]+offset:#x}],rax']
        pointer=c['target'] if c['selector']==MEMORY_FILL else c['pointer']
        length=c['length'] if c['selector']==MEMORY_FILL else c['mode']
        lines += [f'mov eax,{c["selector"]:#x}','mov ebx,1',f'mov rcx,{pointer:#x}',f'mov rdx,{length:#x}',
            f'mov rsi,{c["value"]:#x}','mov rdi,0x8877665544332211','mov r8,0x1122334455667788',
            'call test_wrapper',f'mov [BOX+{0x100+index*32:#x}],rax',f'mov [BOX+{0x108+index*32:#x}],r8']
    lines+=['jmp guest_finished']
    return '\n'.join(lines)+'\n'


def run(qemu,name,calls,*,enabled=False):
    case=dict(name='descriptor-'+name,enabled=enabled,abi=1,address=0x70000,length=32,value=0,
        selector=DESCRIPTOR,descriptor_lab=True,calls=calls)
    build_dir,manifest=build(case);run_dir=new_run('experimental-hv-descriptor-'+name)
    for filename in ('kernel.bin','loader.bin','build.json','layout.inc','lab-service-dispatch.inc','descriptor-guest-requests.inc'):
        shutil.copy2(build_dir/filename,run_dir/filename)
    r=dict(schema='experimental-hv-descriptor-v1',name=name,run_dir=str(run_dir),passed=False,manifest=manifest,
        qemu_sha256=sha256(qemu),sony_bytes_loaded=False,sony_service_implemented=False,native_instruction_credit=0,
        backend='Existing QEMU TCG emulated SVM; authored L1/L2',calls=[],segments=[],ownership=[asdict(x) for x in memory_contract().regions])
    with Execution(qemu,run_dir,manifest) as e:
        try:
            labels=manifest['labels']
            for key in ('call_site','vmexit_observation','ud_handler'):e.breakpoint(labels[key])
            before=e.advance();e.breakpoint(labels['call_site'],False)
            if before['rip']!=labels['call_site']:raise ValueError('Guest failed to reach authored call site')
            def segment(state,targets,phase,first,last):
                after=e.run_until(state,targets,phase,budget=6000)
                e.snapshot(last);r['segments'].append(dict(phase=phase,first=first,last=last,before=state,after=after))
                return after
            for index,c in enumerate(calls):
                prefix=f'call{index}';first=prefix+'_before';e.snapshot(first)
                observation=cpu_observation(e.remote,e.session,before,origin='independent-authored-guest',
                    virtualization=dict(cpuid_svm=True,nested_guest=True,vmmcall_intercept=enabled,accelerator='tcg'))
                entry=dict(index=index,request=c,observation=observation)
                r['calls'].append(entry)
                after=e.advance();entry['after_call']=after;e.snapshot(prefix+'_exit')
                if not enabled:
                    if after['rip']!=labels['ud_handler']:raise ValueError('Disabled descriptor intercept did not cause #UD')
                    entry['fault_frame_hex']=e.remote.memory(after['rsp'],40).hex();break
                vmcb=(run_dir/(prefix+'_exit-vmcb.bin')).read_bytes()
                reason=struct.unpack_from('<Q',vmcb,0x70)[0]
                if reason!=0x81 or after['rip']!=labels['vmexit_observation']:raise ValueError('Expected actual SVM VMMCALL exit')
                payload=(run_dir/(prefix+'_before-payload.bin')).read_bytes()
                memory=memory_contract(lambda a,n:payload[a-0x70000:a-0x70000+n])
                state=GuestState(before,reason,bytes.fromhex(observation['instruction']['bytes_hex']),labels['call_site'])
                result=Dispatcher(laboratory_registry(descriptors=True),enabled=True).dispatch(state,memory)
                entry['planned_result']=asdict(result)
                targets={labels[k] for k in ('transaction_staged','transaction_rolledback','response_ready','rejected')}
                current=after;phase_before=prefix+'_exit';part=0
                while True:
                    phase_after=prefix+f'_handler{part}'
                    current=segment(current,targets,prefix+f'_host{part}',phase_before,phase_after)
                    if current['rip']==labels['rejected']:raise ValueError('Host rejected fixture')
                    if current['rip']==labels['response_ready']:break
                    entry.setdefault('transaction_phases',{})['staged' if current['rip']==labels['transaction_staged'] else 'rolledback']=phase_after
                    targets.remove(current['rip']);phase_before=phase_after;part+=1
                entry['decision_state']=current;entry['dispatch_snapshot']=phase_after
                e.breakpoint(labels['return_aftercall']);resumed=e.advance();e.breakpoint(labels['return_aftercall'],False)
                if resumed!=state.apply(result):raise ValueError('Actual resumption violates service register contract')
                entry['resumed_state']=resumed;e.snapshot(prefix+'_resumed')
                target={labels['guest_finished']} if index==len(calls)-1 else {labels['call_site']}
                next_state=segment(resumed,target,prefix+'_caller',prefix+'_resumed',prefix+'_next')
                entry['next_state']=next_state;before=next_state
            r['final_registers']=before if enabled else after
            e.snapshot('final');r['steps']=e.steps;r['snapshots']=e.snapshots;r['memory_differences']=e.differences()
            r['verified_authored_steps']=len(e.steps);r['count_scope']='Authored scalar steps only; SVM transitions excluded; zero Sony credit'
            e.session.qmp('quit');e.session.proc.wait(timeout=3)
        except Exception as exc:r['error']=f'{type(exc).__name__}: {exc}'
    write_json(run_dir/'report.json',r)
    if not r.get('error'):
        from .descriptor_verify import verify_descriptor_capture
        r['verification']=verify_descriptor_capture(run_dir);r['passed']=True;write_json(run_dir/'report.json',r)
    return r
