"""Authored nested-SVM fixture for synthetic return-only HLE experiments."""
import hashlib
import json
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import threading

from .boot import validate_profile
from .gdb_remote import Remote
from .globe_handoff_probe import decoder
from .harness import ROOT,QemuSession,new_run,sha256,tool,write_json
from .pmap_batch import difference
from .sony_msr_probe import EXPERIMENT_CPU
from .vmmcall_hle import OUTCOMES,classify
from .vmmcall_observer import cpu_observation
from .x86_effects import predict,verify

LABELS='call_site unexpected_site vmexit_observation response_ready unsupported rejected guest_finished ud_handler return_aftercall test_wrapper'.split()
REGIONS=[('mailbox',0x60000,0x1000),('idt',0x65000,0x1000),('vmcb',0x68000,0x1000),
         ('hsave',0x69000,0x1000),('guest_stack',0x6b000,0x1000),('payload',0x70000,0x10000),('host_stack',0x97000,0x1000)]


def build(config,*,response,bad_site=False,bad_selector=False):
    enabled=config['enabled'];s=config['synthetic'];index=OUTCOMES.index(response)
    output=ROOT/f'build/vmmcall-hle-probe/{int(enabled)}-{index}-{int(bad_site)}-{int(bad_selector)}'
    output.mkdir(parents=True,exist_ok=True)
    m=validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    constants={k.upper():int(v) for k,v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base']>>39)&511,DMAP_PDPT=(m['dmap_base']>>30)&511,KERNEL_BYTES=0,
        HLE_ENABLED=int(enabled),RESPONSE=index,RESPONSE_VALUE=0 if index==1 else s['error_code'],
        SELECTOR=s['selector'],SUBOPERATION=s['suboperation'],BUFFER_PHYSICAL=s['buffer_physical'],
        BUFFER_BYTES=s['buffer_bytes'],BAD_SITE=int(bad_site),BAD_SELECTOR=int(bad_selector))
    commands=[]
    for source,role in [('guest/boot/vmmcall-hle-probe.asm','kernel'),('guest/boot/loader.asm','loader')]:
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin','-I',str(output)+'/',str(ROOT/source),'-o',str(output/(role+'.bin'))]
        result=subprocess.run(argv,capture_output=True,timeout=15)
        if result.returncode:raise ValueError(result.stderr.decode())
        commands.append(argv)
        if role=='kernel':constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();at=m['kernel_entry']-m['kernel_va']
    assert raw[at+8:at+16]==b'VMMCHLE1'
    labels=dict(zip(LABELS,struct.unpack_from('<10Q',raw,at+16)))
    manifest=dict(commands=commands,labels=labels,kernel_va=m['kernel_va'],config=config,response=response,
        bad_site=bad_site,bad_selector=bad_selector,
        source_sha256={p:sha256(ROOT/p) for p in ('guest/boot/vmmcall-hle-probe.asm','guest/boot/loader.asm')},
        image_sha256={role:sha256(output/(role+'.bin')) for role in ('kernel','loader')})
    write_json(output/'build.json',manifest)
    return output,manifest


def run_case(qemu,config,name,*,response='unsupported-service',bad_site=False,bad_selector=False):
    build_dir,manifest=build(config,response=response,bad_site=bad_site,bad_selector=bad_selector)
    run=new_run('vmmcall-hle-'+name)
    for filename in ('kernel.bin','loader.bin','layout.inc','build.json'):shutil.copy2(build_dir/filename,run/filename)
    labels=manifest['labels'];kernel=(run/'kernel.bin').read_bytes();md=decoder()
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    argv=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu',EXPERIMENT_CPU,'-m','768','-smp','1',
        '-nodefaults','-nic','none','-display','none','-monitor','none','-serial','none','-S','-no-reboot','-no-shutdown',
        '-kernel',str(run/'loader.bin'),'-initrd',str(run/'kernel.bin'),'-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe']
    r=dict(schema='vmmcall-hle-probe-v1',name=name,run_dir=str(run),passed=False,manifest=manifest,
        qemu_sha256=sha256(qemu),sony_bytes_loaded=False,classification='synthetic-research-only',
        native_instruction_credit=0,security_authorization_created=False,tmr_mapping_completed=False,
        psp_state_created=False,steps=[],snapshots={},memory_differences={})
    conn=None;remote=None;guard=None
    try:
        with QemuSession(str(Path(qemu).resolve()),run,argv) as session:
            guard=threading.Timer(40,session.proc.kill);guard.daemon=True;guard.start()
            conn,_=listener.accept();conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            remote=Remote(conn);remote.command('qSupported:xmlRegisters=i386')
            def breakpoint(at,add=True):
                if remote.command(f'{"Z" if add else "z"}1,{at:x},1')!='OK':raise ValueError('Breakpoint refused')
            def advance():
                packet=remote.command('c');state=remote.architectural_registers()
                if not packet.startswith(('T05','S05')):raise ValueError('Unexpected RSP stop')
                return state
            def snapshot(phase):
                images=[]
                for role,pa,size in REGIONS:
                    path=run/f'{phase}-{role}.bin'
                    session.qmp('pmemsave',dict(val=pa,size=size,filename=str(path)))
                    images.append(dict(role=role,pa=pa,size=size,path=str(path),sha256=sha256(path)))
                r['snapshots'][phase]=images
            def step(state,phase):
                at=state['rip'];offset=at-manifest['kernel_va']
                if not 0<=offset<len(kernel)-15:raise ValueError('Execution escaped authored image')
                i=next(md.disasm(kernel[offset:offset+15],at,count=1))
                if remote.memory(at,i.size)!=bytes(i.bytes):raise ValueError('Authored instruction bytes differ')
                cache={}
                def read(a,n):
                    raw=remote.memory(a,n);cache[(a,n)]=raw;return raw
                effect=predict(i,state,read)
                old=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
                packet=remote.command('s');after=remote.architectural_registers()
                if not packet.startswith(('T05','S05')):raise ValueError('Unexpected authored step')
                writes=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
                verify(i,state,after,lambda a,n:cache[(a,n)],writes)
                r['steps'].append(dict(phase=phase,rip=at,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str,
                    before=state,after=after,reads=[dict(address=a,bytes_hex=raw.hex()) for (a,n),raw in cache.items()],
                    writes_before=old,writes_after=writes,retired=True,classification='authored-synthetic-instruction'))
                return after
            actual='unexpected_site' if bad_site else 'call_site'
            breakpoint(labels[actual]);breakpoint(labels['ud_handler']);breakpoint(labels['vmexit_observation'])
            before=advance()
            if before['rip']!=labels[actual]:raise ValueError('Authored guest did not reach VMMCALL')
            observation=cpu_observation(remote,session,before,origin='independent-authored-guest',
                virtualization=dict(cpuid_svm=True,nested_guest=True,vmmcall_intercept=config['enabled'],accelerator='tcg'))
            r['observation']=observation
            r['calling_function']=labels['test_wrapper']
            r['referenced_memory']=dict(role='owned authored diagnostic payload; not a TMR',
                physical=config['synthetic']['buffer_physical'],size=config['synthetic']['buffer_bytes'])
            r['expected_architectural_behavior']='SVM VMEXIT 0x81' if config['enabled'] else '#UD without VMMCALL intercept'
            try:r['decision']=classify(config,observation,origin='independent-authored-guest',call_site=labels['call_site'],response=response)
            except ValueError as exc:r['decision']=dict(action='reject-unexpected-call',reason=str(exc),native_retirement_credit=0)
            snapshot('before_call');breakpoint(labels[actual],False)
            state=advance();observation['instruction_attempted']=True;r['after_call']=state
            snapshot('after_call')
            if not config['enabled']:
                if state['rip']!=labels['ud_handler']:raise ValueError('Default-off did not deliver #UD')
                r['outcome']='architectural-ud';r['fault_frame_hex']=remote.memory(state['rsp'],40).hex()
            else:
                if state['rip']!=labels['vmexit_observation']:raise ValueError('Missing authored VMEXIT')
                for _ in range(80):
                    if state['rip'] in [labels[k] for k in ('response_ready','unsupported','rejected')]:break
                    state=step(state,'synthetic-host-decision')
                else:raise ValueError('Bounded authored handler exceeded')
                r['host_decision_state']=state;snapshot('after_decision')
                if state['rip']==labels['response_ready'] and response!='unsupported-service':
                    breakpoint(labels['return_aftercall']);resumed=advance();breakpoint(labels['return_aftercall'],False)
                    if resumed['rip']!=labels['return_aftercall']:raise ValueError('Wrong synthetic return point')
                    r['resumed_state']=resumed;snapshot('after_resume');state=resumed
                    for _ in range(40):
                        if state['rip']==labels['guest_finished']:break
                        state=step(state,'synthetic-caller-continuation')
                    else:raise ValueError('Bounded authored continuation exceeded')
                    r['outcome']=response
                else:r['outcome']='rejected' if state['rip']==labels['rejected'] else 'unsupported-service'
                r['final_registers']=state;snapshot('final')
            if not config['enabled']:r['final_registers']=state;snapshot('final')
            r['result_hex']=remote.memory(0x60100,0x30).hex()
            r['subsequent_dependency']='Descriptor submission/completion remains unimplemented' if r['outcome']=='synthetic-success' else 'No synthetic success path entered'
            phases=list(r['snapshots'])
            for first,last in zip(phases,phases[1:]):
                edits=[]
                for a,b in zip(r['snapshots'][first],r['snapshots'][last]):
                    edits.extend(dict(role=a['role'],**edit) for edit in difference(a['pa'],Path(a['path']).read_bytes(),Path(b['path']).read_bytes()))
                r['memory_differences'][first+'->'+last]=edits
            r['verified_synthetic_instruction_count']=len(r['steps'])
            r['count_scope']='Only effect-verified authored host/caller steps; no Sony/native retirement credit, VMRUN/VMEXIT excluded.'
            session.qmp('quit');session.proc.wait(timeout=3)
    except Exception as exc:r['error']=f'{type(exc).__name__}: {exc}'
    finally:
        if guard:guard.cancel()
        if remote:write_json(run/'gdb-transcript.json',remote.log)
        if conn:conn.close()
        listener.close()
    write_json(run/'report.json',r)
    if not r.get('error'):
        from .vmmcall_hle_verify import verify_capture
        r['verification']=verify_capture(run);r['passed']=True;write_json(run/'report.json',r)
    return r
