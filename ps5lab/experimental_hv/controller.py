"""Original lab services executed by the authored SVM host, never Sony code."""
from dataclasses import asdict
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from ..boot import validate_profile
from ..harness import ROOT,new_run,sha256,tool,write_json
from ..vmmcall_hle_probe import LABELS
from ..vmmcall_observer import cpu_observation
from .execution import Execution
from .state import GuestState
from .memory import GuestMemory,Region
from .services import laboratory_registry,CAPABILITIES,MEMORY_FILL,UNSUPPORTED
from .dispatcher import Dispatcher


CASES={
    'default-off':dict(selector=CAPABILITIES,enabled=False),
    'capabilities':dict(selector=CAPABILITIES),
    'fill-valid':dict(selector=MEMORY_FILL,address=0x70020,length=16,value=0x5a),
    'fill-readonly':dict(selector=MEMORY_FILL,address=0x71020,length=16,value=0x5a),
    'fill-unowned':dict(selector=MEMORY_FILL,address=0x72020,length=16,value=0x5a),
    'fill-cross-boundary':dict(selector=MEMORY_FILL,address=0x70ff8,length=16,value=0x5a),
    'fill-overflow':dict(selector=MEMORY_FILL,address=0xfffffffffffffff0,length=32,value=0x5a),
    'fill-bad-byte':dict(selector=MEMORY_FILL,address=0x70020,length=16,value=256),
    'abi-error':dict(selector=CAPABILITIES,abi=2),
    'defined-unsupported':dict(selector=UNSUPPORTED),
    'unknown':dict(selector=0x4c48abcd),
    'sony-selector-control':dict(selector=0x14),
    'fill-valid-repeat':dict(selector=MEMORY_FILL,address=0x70020,length=16,value=0x5a),
}


def memory_contract(reader=None):return GuestMemory([Region(0x70000,0x1000,'lab-guest',writable=True),Region(0x71000,0x1000,'lab-guest')],reader)


def build(case):
    mailbox_case = case.get('mailbox_case')
    descriptors = case.get('descriptor_lab', False)
    if mailbox_case is not None and descriptors:
        raise ValueError('Choose one fixture profile')
    root = ROOT/'build/experimental-hv'
    root.mkdir(parents=True, exist_ok=True)
    output = (Path(tempfile.mkdtemp(prefix='mailbox-', dir=root)) if mailbox_case is not None
              else root/case['name'])
    output.mkdir(exist_ok=True)
    m=validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    c={k.upper():int(v) for k,v in m.items()}
    c.update(DMAP_PML4=(m['dmap_base']>>39)&511,DMAP_PDPT=(m['dmap_base']>>30)&511,KERNEL_BYTES=0,
        HLE_ENABLED=int(case['enabled']),RESPONSE=1,RESPONSE_VALUE=0,SELECTOR=case['selector'],SUBOPERATION=1,
        BUFFER_PHYSICAL=0x70000,BUFFER_BYTES=0x2000,BAD_SITE=0,BAD_SELECTOR=0,
        ABI_VERSION=case['abi'],ARG_ADDRESS=case['address'],ARG_LENGTH=case['length'],ARG_BYTE=case['value'])
    mailbox = None
    if mailbox_case is not None:
        c['MAILBOX_CASE'] = mailbox_case
        if case['enabled']:
            from .mailbox import MailboxState
            if case.get('tmr_lab'):
                from .tmr import TmrState
                mailbox = TmrState()
            else:
                mailbox = MailboxState()
    registry=laboratory_registry(descriptors=descriptors,mailbox=mailbox);(output/'lab-service-dispatch.inc').write_text(registry.assembly_dispatch())
    if descriptors:
        from .descriptor_controller import guest_requests
        (output/'descriptor-guest-requests.inc').write_text(guest_requests(case['calls']))
    commands=[]
    for source,role in [('guest/boot/experimental-hv-probe.asm','kernel'),('guest/boot/loader.asm','loader')]:
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in c.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin','-I',str(output)+'/',
            '-I',str(ROOT/'guest/boot')+'/',str(ROOT/source),'-o',str(output/(role+'.bin'))]
        if descriptors:argv+=['-D','HV_DESCRIPTOR_LAB=1']
        if mailbox_case is not None:argv+=['-D','HV_MAILBOX_LAB=1']
        if case.get('tmr_lab'):argv+=['-D','HV_TMR_LAB=1']
        result=subprocess.run(argv,capture_output=True,timeout=15)
        if result.returncode:raise ValueError(result.stderr.decode())
        commands.append(argv)
        if role=='kernel':c['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();at=m['kernel_entry']-m['kernel_va']
    labels=dict(zip(LABELS,struct.unpack_from('<10Q',raw,at+16)))
    if descriptors:labels.update(zip(('transaction_staged','transaction_rolledback'),struct.unpack_from('<2Q',raw,at+96)))
    sources=['guest/boot/experimental-hv-probe.asm','guest/boot/vmmcall-hle-probe.asm','guest/boot/experimental-hv-dispatch.inc','guest/boot/experimental-hv-caller.inc','guest/boot/loader.asm']
    if descriptors:sources+=['guest/boot/experimental-hv-descriptor.inc','guest/boot/experimental-hv-owned-rw.inc']
    if mailbox_case is not None:
        sources += ['guest/boot/experimental-hv-mailbox.inc','guest/boot/experimental-hv-mailbox-caller.inc',
                    'guest/boot/experimental-hv-owned-rw.inc']
    if case.get('tmr_lab'):
        sources += ['guest/boot/experimental-hv-tmr.inc','guest/boot/experimental-hv-tmr-caller.inc']
    manifest=dict(kernel_va=m['kernel_va'],labels=labels,case=case,commands=commands,registry=registry.describe(),
        source_sha256={p:sha256(ROOT/p) for p in sources},image_sha256={r:sha256(output/(r+'.bin')) for r in ('kernel','loader')})
    write_json(output/'build.json',manifest);return output,manifest


def run(qemu,name,**options):
    case=dict(name=name,enabled=True,abi=1,address=0x70020,length=16,value=0x5a,**{k:v for k,v in options.items() if k not in ('enabled','abi','address','length','value')})
    case.update(options)
    build_dir,manifest=build(case);run_dir=new_run('experimental-hv-'+name)
    for filename in ('kernel.bin','loader.bin','build.json','layout.inc','lab-service-dispatch.inc'):shutil.copy2(build_dir/filename,run_dir/filename)
    r=dict(schema='experimental-hv-execution-v1',name=name,run_dir=str(run_dir),passed=False,manifest=manifest,
        qemu_sha256=sha256(qemu),backend='QEMU TCG emulated SVM; authored L1 host and L2 guest',
        sony_bytes_loaded=False,sony_service_implemented=False,native_instruction_credit=0)
    with Execution(qemu,run_dir,manifest) as e:
        try:
            labels=manifest['labels']
            for key in ('call_site','ud_handler','vmexit_observation'):e.breakpoint(labels[key])
            before=e.advance()
            if before['rip']!=labels['call_site']:raise ValueError('Guest entry/frontier mismatch')
            r['observation']=cpu_observation(e.remote,e.session,before,origin='independent-authored-guest',
                virtualization=dict(cpuid_svm=True,nested_guest=True,vmmcall_intercept=case['enabled'],accelerator='tcg'))
            e.snapshot('before_call');e.breakpoint(labels['call_site'],False)
            after=e.advance();r['after_call']=after;e.snapshot('after_call')
            r['observation']['instruction_attempted']=True
            if case['enabled']:
                vmcb=(run_dir/'after_call-vmcb.bin').read_bytes();reason=struct.unpack_from('<Q',vmcb,0x70)[0]
                state=GuestState(before,reason,bytes.fromhex(r['observation']['instruction']['bytes_hex']),labels['call_site'])
                result=Dispatcher(laboratory_registry(),enabled=True).dispatch(state,memory_contract())
                r['planned_result']=asdict(result)
                if after['rip']!=labels['vmexit_observation'] or reason!=0x81:raise ValueError('No actual VMMCALL VMEXIT')
                decision=e.run_until(after,{labels['response_ready'],labels['rejected']},'executed-hv-dispatch')
                r['decision_state']=decision;e.snapshot('after_dispatch')
                if decision['rip']!=labels['response_ready']:raise ValueError('Executed handler rejected valid fixture')
                e.breakpoint(labels['return_aftercall']);resumed=e.advance();e.breakpoint(labels['return_aftercall'],False)
                if resumed!=state.apply(result):raise ValueError('Guest resume differs from explicit service contract')
                r['resumed_state']=resumed;e.snapshot('after_resume')
                final=e.run_until(resumed,{labels['guest_finished']},'executed-lab-caller',budget=80)
                r['outcome']=result.outcome.value
            else:
                if after['rip']!=labels['ud_handler']:raise ValueError('Default-off architectural exception differs')
                r['fault_frame_hex']=e.remote.memory(after['rsp'],40).hex();final=after;r['outcome']='architectural-ud'
            r['final_registers']=final;e.snapshot('final');r['result_hex']=e.remote.memory(0x60100,0x20).hex()
            r['steps']=e.steps;r['snapshots']=e.snapshots;r['memory_differences']=e.differences()
            r['verified_authored_steps']=len(e.steps);r['count_scope']='Authored host/caller effect-verified steps only; SVM transitions excluded; no Sony retirement credit.'
            e.session.qmp('quit');e.session.proc.wait(timeout=3)
        except Exception as exc:r['error']=f'{type(exc).__name__}: {exc}'
    write_json(run_dir/'report.json',r)
    if not r.get('error'):
        from .verify import verify_capture
        r['verification']=verify_capture(run_dir);r['passed']=True;write_json(run_dir/'report.json',r)
    return r
