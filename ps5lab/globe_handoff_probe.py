"""Guarded continuation through understood bootstrap scalar consumers.

Static prediction is only preflight. Architectural observations come exclusively
from the existing custom QEMU. No synthetic process/thread object is supplied.
"""
import hashlib
import json
from pathlib import Path
import re
import socket
import struct
import threading
import time
from itertools import chain
from functools import lru_cache

from .elf_contract import inspect_elf64,file_offset
from .globe_entry_probe import KERNEL,EXPECTED,ENTRY,TABLES,NX,walk
from .globe_prefix_probe import prepare as prepare_prefix
from .globe_handoff import laboratory_words,low_page,add_low_mapping,LOW_PAGE,LOW_FIELDS
from .gdb_remote import Remote,RemoteError
from .harness import ROOT,QemuSession,new_run,sha256,write_json
from .artifacts import export_artifacts
from .journal import JsonJournal,JournalChain
from .kernel_launch import kernel_cpu_argument,validate_input_record
from .x86_effects import Dependency,predict,verify

OUT=ROOT/'evidence/globe700-handoff'
PROC_INIT=0xffffffff80d3b9f0
HELPER_RETURN=0xffffffff80bc90f3
MAX_STEPS=1024


class Memory:
    def __init__(self,contract,data,words,plan):
        self.loads=[s for s in contract['program_headers'] if s['type']==1]
        self.data=data;self.changed={};self.words=words
        self.write(LOW_PAGE,low_page(words),initial=True)
        self.write(plan['stack_top'],struct.pack('<III',0,plan['module_pfn'],plan['end_pfn']))
    def check(self,at,size,write=False):
        if size<1 or size>4096 or at<0 or at+size>1<<64:raise Dependency('invalid-memory-range',address=at,size=size)
        if 0x70000<=at and at+size<=0x71000:return
        if 0x472<=at and at+size<=0x474:return
        if any(x<=at and at+size<=x+8 for x in LOW_FIELDS):return
        for s in self.loads:
            if s['vaddr']<=at and at+size<=s['vaddr']+s['memsz']:
                if write and not s['flags']&2:raise Dependency('write-to-readonly-original-segment',address=at,size=size)
                return
        raise Dependency('unmapped-or-unexplained-memory',address=at,size=size,write=write)
    def read(self,at,size):
        self.check(at,size);result=bytearray(size)
        for j in range(size):
            a=at+j
            if a in self.changed:result[j]=self.changed[a];continue
            s=next((s for s in self.loads if s['vaddr']<=a<s['vaddr']+s['filesz']),None)
            if s:result[j]=self.data[s['offset']+a-s['vaddr']]
        return bytes(result)
    def write(self,at,data,initial=False):
        if not initial:self.check(at,len(data),write=True)
        for i,b in enumerate(data):self.changed[at+i]=b


def decoder():
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True;return md


def instruction(md,loads,data,rip):
    try:off=file_offset(loads,rip,15)
    except ValueError:raise Dependency('instruction-not-original-file-backed',rip=rip)
    segment=next(s for s in loads if s['vaddr']<=rip<s['vaddr']+s['filesz'])
    if not segment['flags']&1:raise Dependency('instruction-outside-original-executable-segment',rip=rip)
    insn=next(md.disasm(data[off:off+15],rip,count=1),None)
    if insn is None:raise Dependency('instruction-decode-failed',rip=rip)
    insn.reg_name=lru_cache(maxsize=64)(insn.reg_name)
    return insn


def preflight():
    before,loader,tables,mapping,old=prepare_prefix()
    c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();words=laboratory_words(old['segment_mapping'])
    tables,mapping=add_low_mapping(tables,mapping)
    historic=json.loads((ROOT/'evidence/globe700-prefix/report.json').read_text())
    state=dict(historic['entry_registers']);memory=Memory(c,data,words,old['plan'])
    md=decoder();trace=[];stop=None
    for index in range(MAX_STEPS):
        try:
            i=instruction(md,memory.loads,data,state['rip']);effect=predict(i,state,memory.read)
            for w in effect['writes']:memory.check(w['address'],len(bytes.fromhex(w['bytes_hex'])),write=True)
        except Dependency as exc:
            stop=dict(rip=state['rip'],**exc.detail);break
        for w in effect['writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        trace.append(dict(rip=state['rip'],bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic))
        state=effect['after']
    if stop is None:raise ValueError('Preflight exceeded finite bound')
    if not any(r['rip']==HELPER_RETURN for r in trace):raise ValueError('Preflight cannot complete proc/thread helper')
    lab_plan={k:old['plan'][k] for k in ('stack_top','module_page','module_pfn','end_pfn','reservation_end')}
    handoff=dict(schema='globe700-scalar-handoff-v1',kernel_sha256=EXPECTED,plan=lab_plan,words=words,
        low_fields=[dict(address=a,key=k,value=words[k],bytes=8) for a,k in zip(LOW_FIELDS,('window_word','placement_component','physical_delta'))],
        segment_mapping=old['segment_mapping'],loader_sha256=sha256(loader),page_tables_sha256=hashlib.sha256(tables).hexdigest(),
        fail_stop_idt=old['fail_stop_idt'],source_elf_changed=False,kdata_loaded=False,relocations_applied=False,
        low_page_mapped_rw_nx=True,low_page_access_limited_to_three_qwords=True,
        external_relocation_extension_loaded=False,sony_process_or_thread_objects_supplied=False,
        modeled_instruction_count=len(trace),modeled_stop=stop,model_is_execution_evidence=False,
        scope='Three explicit lab scalar fields derived from the map; original kernel initializes its own objects. Stop at first unknown access/instruction or genuine CPU fault.')
    OUT.mkdir(parents=True,exist_ok=True);write_json(OUT/'preflight.json',handoff)
    build=ROOT/'build/globe-handoff';build.mkdir(parents=True,exist_ok=True)
    write_json(build/'model-path.json',dict(trace=trace,stop=stop,execution_evidence=False))
    return before,loader,tables,mapping,handoff,c,data


def run_once(output=OUT,*,prepared=None,memory_factory=None,system_state=None,ram_profile=None,
             max_steps=MAX_STEPS,timeout_seconds=20,complete_large_rep=False,previous_frontier=28,
             dependency_observer=None,qemu=None,cpu_argument=None,laboratory=None,fast_prefix_reference=None,
             observe_vmmcall=False,vmmcall_hle_profile=None,sony_hv_integration_probe=False,
             sony_tmr_contract_probe=False,sony_tmr_hle_continue=False,checkpoint_on_stop=False,
             resume_observer=None,execution_budget_seconds=None):
    continuation=None;resume_checkpoint=None
    if resume_observer:
        requested_plan=prepared[4]['plan'] if prepared else {}
        from .observer_checkpoint import load_observer
        continuation,resume_checkpoint=load_observer(resume_observer,EXPECTED)
        prepared=continuation['prepared'];checkpoint_on_stop=True
        for key in ('native_invlpg_batch','compact_native_snapshots','native_budget_batches','native_window_batches'):
            if requested_plan.get(key):
                prepared[4]['plan'][key]=True;continuation['memory'].plan[key]=True
    before,loader,tables,mapping,h,c,data=preflight() if prepared is None else prepared
    sony_hle=None
    if sony_tmr_hle_continue:
        from .experimental_hv.sony_tmr_hle import SonyTmrHle
        sony_hle=SonyTmrHle(ram_profile)
    extended=prepared is not None
    cpuid_hle=None
    if h['plan'].get('sony_cpuid_hle_continue'):
        from .experimental_hv.sony_cpuid_hle import SonyCpuidHle
        cpuid_hle=SonyCpuidHle()
    output.mkdir(parents=True,exist_ok=True)
    with (output/'attempt-claimed.json').open('x',encoding='utf-8') as f:
        json.dump(dict(kernel_sha256=EXPECTED,scope=h['scope'],concrete_change=h if extended else h['low_fields']),f)
    run=new_run('globe700-scalar-handoff');qemu=Path(qemu) if qemu else ROOT/'build/qemu-display/qemu-system-x86_64.exe'
    r=dict(schema='globe700-scalar-observation-v1',run_dir=str(run),handoff=h,steps=JsonJournal(run/'steps.jsonl'),verified_instruction_count=0,
        new_frontier_instruction_count=0,debugger_step_events=0,timeout_reached=False,trace_limit_reached=False,
        qemu_sha256=sha256(qemu),qemu_process_count=0,first_init_function_completed=False,
        process_thread_helper_completed=False,full_kernel_initialization=False,sony_userspace=False,stop_reason='observing',
        observer_revision='preload-system-v3' if extended else 'rep-rf-v2',effect_checker_sha256=sha256(ROOT/'ps5lab/x86_effects.py'),
        runner_sha256=sha256(ROOT/'ps5lab/globe_handoff_probe.py'),remote_sha256=sha256(ROOT/'ps5lab/gdb_remote.py'),
        timeout_seconds=timeout_seconds,completed_routines=[])
    write_json(run/'handoff.json',h);(run/'tables.bin').write_bytes(tables);(run/'low-fields.bin').write_bytes(low_page(h['words']))
    loader_copy=run/'loader.bin';loader_copy.write_bytes(loader.read_bytes())
    authorization=dict(execution_authorized=True,permitted_use=h['scope'],
        artifacts=dict(kernel=dict(sha256=EXPECTED,provenance='Same user-supplied Globe 7.00 ELF'),
            loader=dict(sha256=sha256(loader_copy),provenance=(
                'Existing source loader with initial GDT aliases and fail-stop selector compatible with native GDT; separate lab preload/EFI allocations'
                if extended else 'Existing source loader unchanged from 28-step experiment; explicit low-field page supplied separately'))))
    write_json(run/'authorization.json',authorization);validate_input_record(run/'authorization.json',{'kernel':KERNEL,'loader':loader_copy})
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(20)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single,one-insn-per-tb=on','-cpu',cpu_argument or kernel_cpu_argument(),
        '-m',str(h['plan'].get('ram_bytes',512<<20)>>20),'-smp','1','-no-user-config','-nodefaults','-nic','none','-display','none','-serial','none','-monitor','none',
        '-no-reboot','-no-shutdown','-S','-kernel',str(loader_copy),'-d','int,guest_errors','-D','qemu-trace.log',
        '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe',
        '-device',f'loader,file={run/"tables.bin"},addr={TABLES:#x},force-raw=on',
        '-device',f'loader,file={run/"low-fields.bin"},addr={LOW_PAGE:#x},force-raw=on']
    if checkpoint_on_stop:args+=['-global','migration.store-global-state=off']
    if h['plan'].get('native_budget_batches'):args+=['-device','ps5-native-budget,id=native-budget']
    if h['plan'].get('titania_uart_compat'):
        args+=['-chardev',f'file,id=titania,path={run/"titania-uart.log"}',
               '-device','ps5-titania-uart,chardev=titania,x-sony-init-compat=on,tx-delay-ns=1',
               '-trace','enable=ps5lab_titania_*']
    if h['plan'].get('mp4_assist_mmio'):args+=['-device','ps5-mp4-assist']
    for s in h['segment_mapping']['segments']:
        raw=data[s['source_offset']:s['source_offset']+s['file_bytes']];path=run/f"segment-{s['index']}.bin";path.write_bytes(raw)
        if sha256(path)!=s['source_sha256']:raise ValueError('Source segment differs')
        args+=['-device',f'loader,file={path},addr={s["staging_physical"]:#x},force-raw=on']
    if extended:
        for key,address in (('preload_path',h['plan']['module_page']),('environment_path',h['plan']['environment_pa'])):
            path=run/(key+'.bin');path.write_bytes(Path(h[key]).read_bytes())
            args+=['-device',f'loader,file={path},addr={address:#x},force-raw=on']
    if laboratory is not None:
        if not h.get('mpbs_laboratory') or laboratory['config']['enabled'] is not True:
            raise ValueError('Laboratory must be prepared and explicitly enabled')
        path=run/'synthetic-data.bin';path.write_bytes(bytes.fromhex(laboratory['payload_hex']))
        args+=['-device',f'loader,file={path},addr={laboratory["config"]["pa"]:#x},force-raw=on']
        r['synthetic_memory_reads']=[];r['dynamic_returns_after_frontier']=[]
    if h.get('pmap_mapping_laboratory'):
        if h['pmap_mapping_laboratory']['config'].get('native_batches'):
            args+=['-icount','shift=0,align=off,sleep=off']
        for region in h['pmap_mapping_laboratory']['regions']:
            path=run/(region['name']+'-initial.bin');path.write_bytes(Path(region['path']).read_bytes())
            args+=['-device',f'loader,file={path},addr={region["pa"]:#x},force-raw=on']
        r['pmap_rep_events']=[]
    cr3_lab=h['plan'].get('native_cr3_kernel_map_lab',{}).get('enabled') is True
    tmr_pages=cr3_lab and h['plan']['native_cr3_kernel_map_lab'].get('tmr_continuation_pages') is True
    if tmr_pages:
        from .native_cr3_lab import snapshot_tmr_gap
    if continuation:
        args+=['-incoming','defer']
        r=continuation['report']
        r.setdefault('qemu_binary_history',[]).append(dict(run=continuation['previous_run'],sha256=r['qemu_sha256']))
        r.update(run_dir=str(run),steps=JournalChain(continuation['step_sources'],run/'steps.jsonl'),
            timeout_reached=False,trace_limit_reached=False,stop_reason='observing',
            resumed_from=str(resume_observer),timeout_seconds=timeout_seconds,qemu_sha256=sha256(qemu))
        r.pop('observer_error',None)
        r.setdefault('capture_segments',[]).append(continuation['previous_run'])
    session=QemuSession(str(qemu),run,args,qtest=cr3_lab);done=threading.Event();remote=None;conn=None;offset=0
    deadline=time.monotonic()+timeout_seconds
    def watchdog():
        while not done.wait(.01):
            trace=run/'qemu-trace.log';over=trace.exists() and trace.stat().st_size>32<<20
            if over or time.monotonic()>=deadline:
                r['timeout_reached']=not over;r['trace_limit_reached']=over
                r['stop_reason']='observer-trace-limit' if over else 'observer-timeout'
                if session.proc is not None and session.proc.poll() is None:session.proc.kill();return
    guard=threading.Thread(target=watchdog,daemon=True);guard.start()
    memory_policy=(memory_factory or Memory)(c,data,h['words'],h['plan']);md=decoder();system={} if system_state is None else system_state
    prefix_steps=[];decoded_cache={}
    if continuation:
        memory_policy=continuation['memory'];system=continuation['system']
        sony_hle=continuation['sony_hle'];cpuid_hle=continuation['cpuid_hle']
        prefix_steps=continuation['prefix_steps']
    try:
        with session:
            r['qemu_process_count']=r.get('qemu_process_count',0)+1;conn,_=listener.accept()
            if extended:conn.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            remote=Remote(conn)
            remote.log=JsonJournal(run/'gdb-events.jsonl')
            remote.command('qSupported:xmlRegisters=i386')
            if 'i386:x86-64' not in remote.command('qXfer:features:read:target.xml:0,1000'):raise RemoteError('ABI differs')
            for at in (() if continuation else (ENTRY,h['fail_stop_idt']['handler'])):
                if remote.command(f'Z1,{at:x},1')!='OK':raise RemoteError('Breakpoint refused')
            def segments(when):
                rows=[]
                for s in h['segment_mapping']['segments']:
                    path=run/f"{when}-{s['index']}.bin";session.qmp('pmemsave',{'val':s['staging_physical'],'size':s['file_bytes'],'filename':str(path)})
                    expected=data[s['source_offset']:s['source_offset']+s['file_bytes']]
                    if extended and when=='after':
                        expected=bytearray(expected)
                        if not r.get('handler_steps') and not r.get('nested_handler_steps'):
                            # The online effect model already contains every
                            # validated write, including preceding VM segments.
                            # Do not parse the complete history once per ELF load.
                            for address,value in memory_policy.changed.items():
                                if s['link_vaddr']<=address<s['link_vaddr']+s['file_bytes']:
                                    offset_in_segment=address-s['link_vaddr']
                                    if 'W' not in s['permissions'] and expected[offset_in_segment]!=value:
                                        raise ValueError('Original read-only bytes written')
                                    expected[offset_in_segment]=value
                        else:
                            for step in chain(prefix_steps,r['steps'],r.get('handler_steps',[]),r.get('nested_handler_steps',[])):
                                for write in step['writes_after']:
                                    address=write['address'];raw=bytes.fromhex(write['bytes_hex'])
                                    start=max(address,s['link_vaddr']);end=min(address+len(raw),s['link_vaddr']+s['file_bytes'])
                                    if start<end:
                                        if 'W' not in s['permissions']:raise ValueError('Original read-only bytes written')
                                        expected[start-s['link_vaddr']:end-s['link_vaddr']]=raw[start-address:end-address]
                        for write in r.get('fault_writes',[]):
                            address=write['address'];raw=bytes.fromhex(write['bytes_hex'])
                            start=max(address,s['link_vaddr']);end=min(address+len(raw),s['link_vaddr']+s['file_bytes'])
                            if start<end:
                                if 'W' not in s['permissions']:raise ValueError('Exception wrote read-only original bytes')
                                expected[start-s['link_vaddr']:end-s['link_vaddr']]=raw[start-address:end-address]
                    if sha256(path)!=hashlib.sha256(expected).hexdigest():raise ValueError('Kernel bytes do not match observed native writes')
                    rows.append(dict(index=s['index'],sha256=sha256(path)))
                r[when+'_segments']=rows
            if continuation:
                from .checkpoint import load_checkpoint
                compatible=None
                if sha256(qemu)!=resume_checkpoint['qemu_sha256']:
                    build=json.loads((ROOT/'evidence/native-forward/build.json').read_text())
                    if (sha256(qemu)!=build['qemu_sha256'] or resume_checkpoint['qemu_sha256'] not in build['checkpoint_compatible_predecessors']
                            or r.get('sony_cpuid_hle_events') and not resume_checkpoint.get('cpu_properties')):
                        raise ValueError('Unvalidated checkpoint binary transition')
                    compatible=resume_checkpoint['qemu_sha256']
                    r['checkpoint_binary_transition']=dict(previous=compatible,current=sha256(qemu),
                        scope='Compatible migration layout; full core/HMP/icount and CPU mediation receipts required')
                load_checkpoint(session,remote,resume_checkpoint,compatible_sha256=compatible)
                state=remote.architectural_registers()
                if state!=r['final_registers']:raise ValueError('Observer/QEMU checkpoint state differs')
                segments('after')
            else:
                segments('before')
                if laboratory is not None:
                    cfg=laboratory['config'];path=run/'synthetic-before.bin'
                    session.qmp('pmemsave',{'val':cfg['pa'],'size':cfg['size'],'filename':str(path)})
                    if sha256(path)!=laboratory['payload_sha256']:raise ValueError('Actual synthetic RAM backing differs from staged payload')
                    r['synthetic_backing_before_sha256']=sha256(path)
                if ram_profile is not None:
                    address=h['loader_start'];assert remote.command(f'Z1,{address:x},1')=='OK'
                    remote.command('c');own=remote.architectural_registers()
                    if own['rip']!=address or own['rax']!=0x2badb002:raise ValueError('Own loader not reached for RAM revalidation')
                    mbi=remote.memory(own['rbx'],88);length,at=struct.unpack_from('<II',mbi,44)
                    if not 0<length<=16384 or at+length>0x100000:raise ValueError('Unbounded live E820')
                    raw=remote.memory(at,length)
                    if hashlib.sha256(raw).hexdigest()!=ram_profile['e820_sha256']:raise ValueError('Live BIOS memory map differs from EFI source')
                    if session.qmp('query-memory-size-summary')!=ram_profile['memory_size_summary']:raise ValueError('Live RAM size differs')
                    (run/'live-e820.bin').write_bytes(raw);r['live_e820_matches_profile']=True
                    remote.command(f'z1,{address:x},1')
                status=remote.command('c');state=remote.architectural_registers()
                if not status.startswith(('T05','S05')) or state['rip']!=ENTRY:raise ValueError('Entry not reached')
                r['entry_registers']=state
                if tmr_pages:
                    from .native_cr3_lab import snapshot_tmr_gap
                    r['tmr_gap_snapshots']={'entry':snapshot_tmr_gap(session,run,'entry')}
                offset=(run/'qemu-trace.log').stat().st_size
                session.qmp('human-monitor-command',{'command-line':'log int,guest_errors' if extended else 'log int,cpu,exec,nochain,guest_errors'})
                remote.command(f'z1,{ENTRY:x},1')
                if fast_prefix_reference is not None:
                    # Passive execution counting is explicitly distinct from full
                    # independent per-instruction register/effect verification.
                    from .mpbs_trace import compare_prefix_trace
                    import gzip
                    refdir=Path(fast_prefix_reference)
                    refpath=refdir/'report.json'
                    reference=json.loads(refpath.read_text() if refpath.exists() else gzip.decompress((refdir/'report.json.gz').read_bytes()))
                    proof=json.loads((refdir/'independent-verification.json').read_text())
                    if laboratory is None or not proof['passed']:raise ValueError('Fast prefix requires verified laboratory reference')
                    ref_run=Path(reference['run_dir'])
                    table_match=(run/'tables.bin').read_bytes()==(ref_run/'tables.bin').read_bytes()
                    pmap_delta=h.get('pmap_mapping_laboratory',{}).get('baseline_tables_sha256')==sha256(ref_run/'tables.bin')
                    if not (table_match or pmap_delta) or (run/'preload_path.bin').read_bytes()!=(ref_run/'preload_path.bin').read_bytes():
                        raise ValueError('Fast prefix mapping or EFI input differs from verified reference')
                    frontier=0xffffffff80aa3704 if h.get('pmap_mapping_laboratory') else 0xffffffff808c483f
                    checkpoint_index=next(n for n,s in enumerate(reference['steps']) if s['rip']==frontier)
                    prefix_steps=reference['steps'][:checkpoint_index]
                    expected_checkpoint=reference['steps'][checkpoint_index]['before']
                    assert remote.command(f'Z1,{frontier:x},1')=='OK'
                    session.qmp('human-monitor-command',{'command-line':'log exec,nochain,int,guest_errors'})
                    trace_start=(run/'qemu-trace.log').stat().st_size
                    stopped=remote.command('c');state=remote.architectural_registers()
                    session.qmp('human-monitor-command',{'command-line':'log int,guest_errors'})
                    remote.command(f'z1,{frontier:x},1')
                    if not stopped.startswith(('T05','S05')) or state!=expected_checkpoint:
                        raise ValueError('Fast prefix frontier registers differ')
                    text_trace=(run/'qemu-trace.log').read_bytes()[trace_start:].decode(errors='replace')
                    if re.search(r'v=[0-9a-f]+ e=',text_trace):raise ValueError('Exception during fast prefix')
                    r['fast_prefix']=compare_prefix_trace(text_trace,prefix_steps,frontier)
                    r['fast_prefix'].update(reference_directory=str(refdir),trace_start=trace_start,frontier_registers=state,checkpoint_rip=frontier)
                    changed=set()
                    for step in prefix_steps:
                        for w in step['writes_after']:
                            at=w['address'];raw=bytes.fromhex(w['bytes_hex']);memory_policy.write(at,raw)
                            changed.update(range(at,at+len(raw)))
                        for change in step.get('system_effects',[]):
                            if change['kind'] in ('gdt','idt'):
                                system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
                            elif change['kind']=='synthetic-sony-msr':system['_sony_shadow'][change['msr']]=change['value']
                            elif change['kind']=='architectural-msr':system.setdefault('_architectural_msr',{})[change['msr']]=change['value']
                    addresses=sorted(changed);ranges=[]
                    for at in addresses:
                        if ranges and at==ranges[-1][1] and ranges[-1][1]-ranges[-1][0]<4096:ranges[-1][1]+=1
                        else:ranges.append([at,at+1])
                    for start,end in ranges:
                        expected_bytes=bytes(memory_policy.changed[a] for a in range(start,end))
                        if remote.memory(start,end-start)!=expected_bytes:raise ValueError('Fast prefix final memory differs from verified reference')
                    r['fast_prefix']['all_reference_native_writes_match_live_memory']=True
                    r['fast_prefix']['retired_original_prefix']=r['fast_prefix']['cross_checked_original_instruction_count']
            for event in range(max_steps):
                if execution_budget_seconds is not None and time.monotonic()>=deadline-timeout_seconds+execution_budget_seconds:
                    r.update(stop_reason='bounded-execution-budget',final_registers=state);break
                before_state=state if extended else remote.architectural_registers();cache={};alias_ad=[]
                memory_policy.native_access_state=before_state
                active=getattr(memory_policy,'active_cr3',False);accesses=[]
                def access(at,size,kind):
                    if active:
                        from .native_cr3_lab import check_access
                        accesses.append((check_access(memory_policy,before_state,at,size,kind),kind))
                if h.get('pmap_mapping_laboratory') and event%5000==0:
                    write_json(output/'checkpoint.json',dict(event=event,verified_suffix_or_total=r['verified_instruction_count'],
                        inferred_prefix=r.get('fast_prefix',{}).get('retired_original_prefix'),registers=before_state,
                        wall_seconds=round(time.monotonic()-(deadline-timeout_seconds),3)))
                def cached(at,size):
                    if (at,size) in cache:return cache[(at,size)]
                    for (base,length),raw in cache.items():
                        if base<=at and at+size<=base+length:return raw[at-base:at-base+size]
                    raise KeyError((at,size))
                def read_guest(at,size):
                    memory_policy.check(at,size)
                    if active:access(at,size,'read')
                    else:
                        for address in (at,at+size-1):
                            if not walk(tables,address)['present']:raise Dependency('unmapped-page',address=at,size=size)
                    raw=remote.memory(at,size)
                    if active and h['plan'].get('experimental_large_ram'):
                        change=memory_policy.reconcile_table_alias(at,raw)
                        if change:alias_ad.append(change)
                    cache[(at,size)]=raw;return raw
                try:
                    pc=before_state['rip']
                    if pc not in decoded_cache:decoded_cache[pc]=instruction(md,memory_policy.loads,data,pc)
                    i=decoded_cache[pc]
                    if cr3_lab and i.address==0xffffffff80aa44ac:
                        from .native_cr3_lab import inject_and_switch
                        item,state=inject_and_switch(remote,session,run,memory_policy,tables,before_state,i,system)
                        r['steps'].append(item);r['native_cr3_kernel_map_lab']=item['extension']
                        r['verified_instruction_count']+=1;r['debugger_step_events']+=1
                        r['final_registers']=state
                        continue
                    if active:
                        access(i.address,i.size,'execute')
                        if remote.memory(i.address,i.size)!=bytes(i.bytes):raise ValueError('Post-CR3 original instruction bytes differ')
                    if h.get('pmap_mapping_laboratory',{}).get('config',{}).get('stop_at_rip')==i.address:
                        r.update(stop_reason='native-function-return-checkpoint',final_registers=before_state);break
                    if h.get('pmap_mapping_laboratory'):
                        if h['pmap_mapping_laboratory']['config'].get('native_batches'):
                            from .pmap_batch import observe_batch
                            batch=observe_batch(remote,session,run,before_state,i,system,memory_policy)
                            if batch is not None:
                                item=batch['item'];r['steps'].append(item)
                                r['instrumented_batch_instructions']=r.get('instrumented_batch_instructions',0)+item['instrumented_instruction_events']
                                r['final_registers']=state=batch['state']
                                write_json(output/'batch-progress.json',dict(event=event,
                                    verified=r['verified_instruction_count'],instrumented=r['instrumented_batch_instructions'],
                                    rip=state['rip'],kind=item.get('scan_semantics',{}).get('kind'),
                                    sysinit_callbacks_completed=r.get('sysinit_callbacks_completed',0),
                                    wall_seconds=round(time.monotonic()-(deadline-timeout_seconds),3)))
                                if batch['stop']:
                                    r.update(stop_reason='native-exception-during-pmap-batch',dependency=batch['dependency']);break
                                continue
                        from .pmap_lab import observe_rep
                        result=observe_rep(remote,session,run,before_state,i,system,memory_policy,tables)
                        if result is not None:
                            item=result['item'];r['steps'].append(item);r['pmap_rep_events'].append(item)
                            r['debugger_step_events']+=1;r['verified_instruction_count']+=int(item['retired'])
                            r['final_registers']=state=result['state']
                            if result['stop']:
                                r.update(stop_reason='pmap-rep-partial-page-fault',fault_writes=result['fault_writes'],
                                         dependency=dict(rip=i.address,reason='unmapped-after-partial-rep',address=state['cr2'],
                                                         completed_iterations=item['rep_iterations'],remaining_iterations=state['rcx']))
                                break
                            continue
                    if laboratory is not None and i.address==0xffffffff808c4dbe:
                        raise Dependency('invalid-synthetic-selector',masked_value=before_state['rcx'],
                                         field_va=0xffff80000009b360,accepted_masked_values=[0x20,0x40])
                    if not extended and remote.memory(i.address,i.size)!=bytes(i.bytes):raise ValueError('Original instruction differs')
                    if sony_hle is not None:
                        resumed=sony_hle.apply(remote,before_state,i,memory_policy)
                        if resumed is not None:
                            r['sony_tmr_hle_events']=sony_hle.events
                            write_json(output/'sony-tmr-hle.json',sony_hle.events)
                            r['final_registers']=state=resumed
                            continue
                    if cpuid_hle is not None:
                        resumed=cpuid_hle.apply(remote,session,before_state,i,memory_policy,system)
                        if resumed is not None:
                            r['sony_cpuid_hle_events']=cpuid_hle.events
                            write_json(output/'sony-cpuid-hle.json',cpuid_hle.events)
                            r['final_registers']=state=resumed
                            continue
                    debug_hmp=None
                    if sony_hle is not None and i.mnemonic=='mov' and re.search(r', dr[012367]$',i.op_str):
                        debug_hmp=session.qmp('human-monitor-command',{'command-line':'info registers'})
                        measured={}
                        for n in (0,1,2,3,6,7):
                            match=re.search(f'DR{n}'+r'=([0-9a-f]{16})',debug_hmp,re.I)
                            if not match:raise Dependency('missing-debug-register-readback',register=n)
                            measured[f'dr{n}']=int(match[1],16)
                        system['_debug_registers']=measured
                    if sony_hle is not None and i.mnemonic in ('sgdt','sidt','sldt','str'):
                        debug_hmp=session.qmp('human-monitor-command',{'command-line':'info registers'})
                        measured={}
                        for label in ('GDT','IDT'):
                            match=re.search(label+r'=\s*([0-9a-f]+)\s+([0-9a-f]+)',debug_hmp,re.I)
                            if not match:raise Dependency('missing-descriptor-readback',register=label)
                            measured[label.lower()+'_base']=int(match[1],16);measured[label.lower()+'_limit']=int(match[2],16)
                        for label in ('LDT','TR'):
                            match=re.search(label+r'\s*=\s*([0-9a-f]+)',debug_hmp,re.I)
                            if not match:raise Dependency('missing-descriptor-readback',register=label)
                            measured[label.lower()]=int(match[1],16)
                        system['_descriptor_registers']=measured
                    lbr_hmp=None
                    if sony_hle is not None and i.mnemonic=='rdmsr' and before_state['rcx'] in (0x1db,0x1dc,0x1dd,0x1de):
                        lbr_hmp=session.qmp('human-monitor-command',{'command-line':'info registers'})
                        measured={}
                        for msr in (0x1db,0x1dc,0x1dd,0x1de):
                            match=re.search(f'PS5LAB_ARCH_MSR_{msr:x}='+r'([0-9a-f]{16})',lbr_hmp,re.I)
                            if not match:raise Dependency('missing-real-lbr-readback',msr=msr)
                            measured[msr]=int(match[1],16)
                        system['_legacy_lbr']=measured
                    if i.mnemonic=='rdtsc' and h['plan'].get('native_tsc_receipts'):
                        from .x86_effects import validate_rdtsc_context
                        validate_rdtsc_context(before_state,system)
                        # Preflight has no operand-memory effects. The external
                        # timestamp is admitted only after QEMU actually samples it.
                        expected=dict(reads=[],writes=[])
                    else:expected=predict(i,before_state,read_guest,system_state=system)
                    for w in expected['writes']:
                        at=w['address'];size=len(bytes.fromhex(w['bytes_hex']));memory_policy.check(at,size,write=True)
                        if active:access(at,size,'write')
                        else:
                            for address in (at,at+size-1):
                                got=walk(tables,address)
                                if not got['present'] or not got['steps'][-1]['entry']&2:raise Dependency('unmapped-or-readonly-write',address=at,size=size)
                except Dependency as exc:
                    r.update(stop_reason='stopped-before-unexplained-dependency',dependency=dict(rip=before_state['rip'],**exc.detail),final_registers=before_state)
                    if active and i.mnemonic=='vmmcall':
                        r['dependency'].update(classification='missing-platform-hypercall-contract',
                            bytes_hex=i.bytes.hex(),register_arguments={k:before_state[k] for k in ('rax','rbx','rcx','rdx')},
                            efer_svme=bool(before_state['efer']&(1<<12)),
                            qemu_expected_exception=6,exception_executed=False,successful_response_fabricated=False)
                        if (before_state['rax']==0x14 and i.address==0xffffffff80dc24df and
                                (observe_vmmcall or sony_hv_integration_probe or sony_tmr_contract_probe or tmr_pages
                                 or vmmcall_hle_profile and vmmcall_hle_profile.get('enabled') is True)):
                            from .vmmcall_observer import inspect_sony
                            r['vmmcall_observation']=inspect_sony(remote,session,run,before_state,memory_policy,system,r['steps'])
                            if sony_hv_integration_probe:
                                from .experimental_hv.sony_probe import inspect_observation
                                r['sony_hv_integration_probe']=inspect_observation(r['vmmcall_observation'])
                                write_json(run/'sony-hv-integration.json',r['sony_hv_integration_probe'])
                            if sony_tmr_contract_probe:
                                from .experimental_hv.sony_probe import compare_tmr_contract
                                r['sony_tmr_contract']=compare_tmr_contract(r['vmmcall_observation'],memory_policy)
                                write_json(run/'sony-tmr-contract.json',r['sony_tmr_contract'])
                            if vmmcall_hle_profile:
                                from .vmmcall_hle import observe_sony
                                r['vmmcall_hle']=observe_sony(vmmcall_hle_profile,r['vmmcall_observation'],r['steps'],run)
                    if dependency_observer is not None and not active:
                        r.update(dependency_observer(remote,session,before_state,i,exc.detail,system,memory_policy,tables))
                        r['verified_instruction_count']+=r.get('verified_extra_instructions',0)
                    break
                writes_before=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in expected['writes'] if not (h['plan'].get('titania_uart_compat') and w['address']==0xffffafe1c1010104) and not (h['plan'].get('mp4_assist_mmio') and memory_policy.mp4_offset(w['address'],len(bytes.fromhex(w['bytes_hex']))) is not None)]
                mmio_trace_start=(run/'qemu-trace.log').stat().st_size
                cpuid_counter=None
                xcr0_before=None
                fpu_before=None
                aux_before=None
                if cpuid_hle and cpuid_hle.enabled and i.mnemonic=='cpuid':
                    from .experimental_hv.sony_cpuid_hle import qmp_read,QUERIES
                    cpuid_counter=qmp_read(session,cpuid_hle.cpu_path,QUERIES)
                if h['plan'].get('native_xstate_receipts') and i.mnemonic=='xsetbv':
                    from .experimental_hv.sony_cpuid_hle import qmp_read
                    xcr0_before=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-xcr0')
                if h['plan'].get('native_xstate_receipts') and i.mnemonic in ('fninit','fldcw','ldmxcsr'):
                    from .experimental_hv.sony_cpuid_hle import qmp_read
                    fpu_before=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-fpu-control')
                if h['plan'].get('native_xstate_receipts') and i.mnemonic=='wrmsr' and before_state['rcx']&0xffffffff==0xc0000103:
                    from .experimental_hv.sony_cpuid_hle import qmp_read
                    aux_before=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-tsc-aux')
                bulk=complete_large_rep and i.mnemonic.startswith('rep ') and before_state['rcx']>32
                if bulk:
                    assert remote.command(f'Z1,{i.address+i.size:x},1')=='OK'
                    stopped=remote.command('c');after=remote.architectural_registers()
                    remote.command(f'z1,{i.address+i.size:x},1')
                else:
                    if laboratory is not None and i.address==0xffffffff808c483f:
                        watch=0xffff80000009b6c4
                        assert remote.command(f'Z3,{watch:x},8')=='OK'
                        assert remote.command(f'Z1,{i.address+i.size:x},1')=='OK'
                        stopped=remote.command('c');after=remote.architectural_registers()
                        r['frontier_watchpoint']=dict(stop_packet=stopped,before=before_state,after=after)
                        assert remote.command(f'z3,{watch:x},8')=='OK'
                        assert remote.command(f'z1,{i.address+i.size:x},1')=='OK'
                        if after['rip']==i.address:
                            stopped=remote.command('s');after=remote.architectural_registers()
                    else:stopped=remote.command('s');after=remote.architectural_registers()
                item=dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str,
                    before=before_state,after=after,reads=expected['reads'],writes_before=writes_before,
                    mode='rep-to-end-hardware-breakpoint' if bulk else 'single-step',
                    system_before={k:v for k,v in system.items() if not k.startswith('_')})
                if cpuid_counter is not None:
                    observed_counter=qmp_read(session,cpuid_hle.cpu_path,QUERIES)
                    if observed_counter['value']!=cpuid_counter['value']+1:raise ValueError('Native CPUID did not use the enabled provider')
                    item['cpuid_personality_queries']=dict(before=cpuid_counter,after=observed_counter)
                if alias_ad:item['alias_hardware_ad']=alias_ad
                if debug_hmp is not None:item['debug_hmp_before']=debug_hmp
                if lbr_hmp is not None:item['lbr_hmp_before']=lbr_hmp
                if not stopped.startswith(('T05','S05')) or after['rip']==h['fail_stop_idt']['handler']:
                    r.update(stop_reason='cpu-fault-or-unexpected-stop',failed_step=item,final_registers=after);break
                count=before_state['rcx']-after['rcx'] if i.mnemonic.startswith('rep ') else None
                if i.mnemonic=='rdtsc' and h['plan'].get('native_tsc_receipts'):
                    trace_end=(run/'qemu-trace.log').stat().st_size
                    with (run/'qemu-trace.log').open('rb') as trace:
                        trace.seek(mmio_trace_start);fragment=trace.read(trace_end-mmio_trace_start).decode()
                    samples=re.findall(r'PS5LAB_NATIVE_RDTSC rip=([0-9a-f]{16}) value=([0-9a-f]{16})',fragment)
                    if len(samples)!=1 or int(samples[0][0],16)!=i.address:raise ValueError('Missing unique native TSC sample')
                    system['_native_tsc_sample']=dict(rip=i.address,value=int(samples[0][1],16))
                    item['native_tsc_receipt']=dict(start=mmio_trace_start,end=trace_end,text=fragment,**system['_native_tsc_sample'])
                predicted=predict(i,before_state,cached,rep_count=count,system_state=system)
                observed=[]
                for w in predicted['writes']:
                    if h['plan'].get('mp4_assist_mmio') and memory_policy.mp4_offset(w['address'],len(bytes.fromhex(w['bytes_hex']))) is not None:
                        trace_end=(run/'qemu-trace.log').stat().st_size
                        with (run/'qemu-trace.log').open('rb') as trace:
                            trace.seek(mmio_trace_start);fragment=trace.read(trace_end-mmio_trace_start).decode()
                        events=re.findall(r'PS5LAB_MP4_WRITE offset=([0-9a-f]{4}) value=([0-9a-f]{8}) size=4',fragment)
                        off=memory_policy.mp4_offset(w['address'],4)
                        if len(events)!=1 or int(events[0][0],16)!=off or int(events[0][1],16).to_bytes(4,'little').hex()!=w['bytes_hex']:
                            raise ValueError('Missing native MP4 device write')
                        item['mp4_write_trace']=dict(start=mmio_trace_start,end=trace_end,text=fragment)
                    if h['plan'].get('titania_uart_compat') and w['address']==0xffffafe1c1010104:
                        trace_end=(run/'qemu-trace.log').stat().st_size
                        fragment=(run/'qemu-trace.log').read_bytes()[mmio_trace_start:trace_end].decode()
                        events=re.findall(r'ps5lab_titania_write offset=0x4 value=0x([0-9a-f]+) size=4',fragment)
                        if len(events)!=1:raise ValueError('Missing unique real Titania TX MMIO write')
                        value=int(events[0],16)
                        observed.append(dict(address=w['address'],bytes_hex=value.to_bytes(4,'little').hex()))
                        item['titania_tx_trace']=dict(start=mmio_trace_start,end=trace_end,text=fragment)
                    else:observed.append(dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()))
                try:verify(i,before_state,after,cached,observed,system_state=system)
                except ValueError:
                    item['writes_after']=observed;r['failed_step']=item;r['final_registers']=after
                    r['stop_reason']='observer-effect-mismatch';raise
                item['writes_after']=observed;item['flags_mask']=predicted['flags_mask']
                item['retired']=not i.mnemonic.startswith('rep ') or after['rip']==i.address+i.size
                item['rep_iterations']=count
                if predicted.get('system_effects'):
                    item['system_effects']=predicted['system_effects']
                    if any(change['kind'] not in ('native-invlpg','xcr0','fpu-control','tsc-aux') for change in predicted['system_effects']):
                        hmp=session.qmp('human-monitor-command',{'command-line':'info registers'});item['system_hmp_after']=hmp
                    for change in predicted['system_effects']:
                        if change['kind']=='tsc-aux':
                            measured=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-tsc-aux')
                            if aux_before is None or measured['value']!=change['value']:raise ValueError('Native TSC_AUX readback differs')
                            item['native_tsc_aux_readback']=dict(before=aux_before,after=measured,cpu_path=cpuid_hle.cpu_path)
                        elif change['kind']=='fpu-control':
                            measured=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-fpu-control')
                            if fpu_before is None:raise ValueError('Missing FPU preimage')
                            expected_fpu=json.loads(fpu_before['value']);expected_fpu.update(change['updates'])
                            if json.loads(measured['value'])!=expected_fpu:raise ValueError('Native FPU control readback differs')
                            item['native_fpu_readback']=dict(before=fpu_before,after=measured,cpu_path=cpuid_hle.cpu_path)
                        elif change['kind']=='xcr0':
                            measured=qmp_read(session,cpuid_hle.cpu_path,'x-ps5lab-xcr0')
                            if xcr0_before is None or measured['value']!=change['value']:raise ValueError('Native XCR0 readback differs')
                            item['native_xcr0_readback']=dict(before=xcr0_before,after=measured,cpu_path=cpuid_hle.cpu_path)
                            system['_xcr0']=measured['value']
                        elif change['kind'] in ('gdt','idt'):
                            match=re.search(change['kind'].upper()+r'=\s*([0-9a-f]+)\s+([0-9a-f]+)',hmp,re.I)
                            if not match or (int(match[1],16),int(match[2],16))!=(change['base'],change['limit']):raise ValueError('Descriptor-table hardware state differs')
                            system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
                        elif change['kind']=='synthetic-sony-msr':
                            msr=change['msr']
                            label=('CONTROL' if msr==0xc000010f else 'BANK'+str(msr-0xc0000110))
                            match=re.search('PS5LAB_SYNTHETIC_SONY_'+label+r'=([0-9a-f]{16})',hmp,re.I)
                            if not match or int(match[1],16)!=change['value']:
                                raise ValueError('Synthetic MSR shadow readback differs from retired write')
                            system['_sony_shadow'][msr]=change['value']
                        elif change['kind']=='tr':
                            match=re.search(r'TR\s*=\s*([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)',hmp,re.I)
                            if not match or tuple(int(v,16) for v in match.groups())!=(change['selector'],change['base'],change['limit']):
                                raise ValueError('Native task-register state differs')
                        elif change['kind']=='architectural-msr':
                            match=re.search(f'PS5LAB_ARCH_MSR_{change["msr"]:x}='+r'([0-9a-f]{16})',hmp,re.I)
                            if not match or int(match[1],16)!=change['value']:
                                raise ValueError('Architectural MSR readback differs')
                            system.setdefault('_architectural_msr',{})[change['msr']]=change['value']
                if extended:
                    for w in observed:memory_policy.write(w['address'],bytes.fromhex(w['bytes_hex']))
                if active:
                    from .native_cr3_lab import record_access
                    for result,kind in accesses:record_access(memory_policy,result,kind)
                r['steps'].append(item);r['debugger_step_events']+=1
                if laboratory is not None:
                    if i.address==0xffffffff808c483f:item['mode']='frontier-read-watchpoint'
                    cfg=laboratory['config']
                    for read in item['reads']:
                        if cfg['va']<=read['address']<cfg['va']+cfg['size']:
                            r['synthetic_memory_reads'].append(dict(rip=i.address,**read))
                    if i.address==0xffffffff808c483f:
                        r['frontier_retirement']=item
                    if i.mnemonic=='ret' and r.get('frontier_retirement'):
                        r['dynamic_returns_after_frontier'].append(dict(rip=i.address,return_rip=after['rip']))
                if item['retired']:
                    r['verified_instruction_count']+=1
                    if r['verified_instruction_count']>previous_frontier:r['new_frontier_instruction_count']+=1
                if i.mnemonic=='call' and i.address==0xffffffff80bcedae:
                    r['application_allocation_call']=dict(rip=i.address,registers=before_state)
                if i.mnemonic=='ret' and after['rip']==0xffffffff80bcedb3:
                    request=r['application_allocation_call']['registers'];pa=after['rax'];length=request['rcx']
                    backed=bool(pa and any(x['type']==1 and x['base']<=pa and pa+length<=x['end'] for x in ram_profile['e820']))
                    if pa and not backed:raise ValueError('Native application allocation is outside measured RAM')
                    r['application_allocation_result']=dict(return_rip=after['rip'],address=pa,length=length,backed=backed)
                if i.address==0xffffffff80bcaad8 and item['retired'] and h['plan'].get('native_msgbuf_owner'):
                    from .pmap_lab import adopt_native_msgbuf
                    r['native_msgbuf_allocation']=adopt_native_msgbuf(remote,session,run,memory_policy,r['steps'],ram_profile,r['application_allocation_result'])
                if item['retired'] and h['plan'].get('native_bios_reads'):
                    from .pmap_lab import BIOS_MAP_CALLS,BIOS_MAP_RETURNS,adopt_native_bios
                    if i.address in BIOS_MAP_CALLS and i.mnemonic=='call':r['native_bios_map_call']=item
                    if i.mnemonic=='ret' and after['rip'] in BIOS_MAP_RETURNS:
                        receipts=r.setdefault('native_bios_aliases',[])
                        receipt=adopt_native_bios(remote,session,run,memory_policy,r['native_bios_map_call'],after,receipts)
                        receipts.append(receipt)
                if (item['retired'] and i.address==0xffffffff80a9b20c
                        and h['plan'].get('native_acpi_reads') and not r.get('native_acpi_pool')):
                    from .pmap_lab import adopt_native_acpi
                    r['native_acpi_pool']=adopt_native_acpi(remote,session,run,memory_policy,item,ram_profile)
                if item['retired'] and h['plan'].get('native_vm_boot_owner'):
                    from .pmap_lab import vm_boot_return_site,adopt_native_vm_boot
                    adopted=len(r.get('native_vm_boot_regions',[]))
                    if i.mnemonic=='call' and vm_boot_return_site(h['plan'],i.address+5,adopted):r['native_vm_boot_map_call']=item
                    if i.mnemonic=='ret' and vm_boot_return_site(h['plan'],after['rip'],adopted):
                        receipts=r.setdefault('native_vm_boot_regions',[])
                        receipts.append(adopt_native_vm_boot(remote,session,run,memory_policy,
                            r['native_vm_boot_map_call'],after,r['steps'],ram_profile,receipts))
                if item['retired'] and i.address==0xffffffff8074c060:
                    r['sysinit_reached']=True
                    r['sysinit_entry_event']=dict(rip=i.address,before=before_state,after=after,bytes_hex=i.bytes.hex())
                if item['retired'] and i.address==0xffffffff8074c1a0:
                    callbacks=r.setdefault('sysinit_callbacks',[])
                    callbacks.append(dict(index=len(callbacks)+1,target=after['rip'],argument=before_state['rdi'],
                        descriptor_slot=before_state['r12'],entered=True,returned=False))
                if item['retired'] and i.mnemonic=='ret' and after['rip']==0xffffffff8074c1a2:
                    callbacks=r.setdefault('sysinit_callbacks',[])
                    if not callbacks or callbacks[-1]['returned']:raise ValueError('Unpaired native SYSINIT return')
                    callbacks[-1]['returned']=True
                    r['sysinit_callbacks_completed']=sum(x['returned'] for x in callbacks)
                if item['retired'] and i.address==0xffffffff8074c23a and after['rip']==0xffffffff80750880:
                    r['sysinit_dispatch_completed']=True
                    r['sysinit_dispatch_exit_event']=dict(rip=i.address,after=after)
                if after['rip']==HELPER_RETURN:r['process_thread_helper_completed']=True
                returns={0xffffffff80bc72d0:'preload pointer relocation',0xffffffff80bc910f:'native preload/bootstrap metadata helper',
                         0xffffffff80bc9118:'boot parameter initialization',0xffffffff80bc9399:'native pcpu initialization',
                         0xffffffff80bc93c5:'native DPCPU initialization'}
                if system.get('_sony_msr_experiment'):
                    returns.update({0xffffffff80bc9b38:'original CPU initialization under synthetic Sony MSRs',
                        0xffffffff80bc9b3d:'original cache initialization',
                        0xffffffff80bc7423:'original EFI conversion',
                        0xffffffff80bc9e67:'original EFI/SMAP memory callback'})
                if i.mnemonic=='ret' and after['rip'] in returns:r['completed_routines'].append(dict(return_rip=after['rip'],role=returns[after['rip']]))
                if after['rip']==ENTRY+0x24:r['first_init_function_completed']=True
                if i.mnemonic=='ret' and after['rip']==0xffffffff80bca015:
                    r['pmap_returned']=True
                    r['completed_routines'].append(dict(return_rip=after['rip'],role='original native pmap 80AA3480'))
                r['final_registers']=after
                state=after
            else:r['stop_reason']='finite-instruction-limit'
            r['stop_registers_hmp']=session.qmp('human-monitor-command',{'command-line':'info registers'})
            for label,at,size in (('low_page_final',LOW_PAGE,4096),('proc0_final',0xffffffff83e44de0,0xc00),('thread0_final',0xffffffff83e44750,0x600)):
                path=run/(label+'.bin');session.qmp('pmemsave',{'val':(at if at==LOW_PAGE else walk(tables,at)['physical']),'size':size,'filename':str(path)})
                r[label]=dict(path=str(path),sha256=sha256(path))
            observed=run/'observed-tables.bin';session.qmp('pmemsave',{'val':TABLES,'size':len(tables),'filename':str(observed)})
            if laboratory is not None:
                cfg=laboratory['config'];path=run/'synthetic-after.bin'
                session.qmp('pmemsave',{'val':cfg['pa'],'size':cfg['size'],'filename':str(path)})
                if sha256(path)!=laboratory['payload_sha256']:raise ValueError('Read-only synthetic backing changed')
                r['synthetic_backing_after_sha256']=sha256(path)
            if h.get('pmap_mapping_laboratory'):
                r['pmap_final_regions']=[]
                for region,buffer in zip(memory_policy.pmap_regions,memory_policy.buffers):
                    path=run/(region['name']+'-final.bin')
                    session.qmp('pmemsave',{'val':region['pa'],'size':region['size'],'filename':str(path)})
                    digest=sha256(path)
                    if getattr(memory_policy,'active_cr3',False):
                        from .native_cr3_lab import reconcile_ad
                        r.setdefault('native_cr3_hardware_ad_changes',[]).extend(reconcile_ad(memory_policy,region,path.read_bytes()))
                    if digest!=hashlib.sha256(buffer).hexdigest():raise ValueError('Pmap final physical RAM differs from verified writes')
                    r['pmap_final_regions'].append(dict(path=str(path),sha256=digest,pa=region['pa'],va=region['va'],size=region['size']))
            if tmr_pages:
                r['tmr_gap_snapshots']['stop']=snapshot_tmr_gap(session,run,'stop')
            segments('after')
            if checkpoint_on_stop:
                # Native execution is over. Checkpoint I/O has its own bounded
                # timeout and must not be killed by the execution watchdog.
                done.set()
                from .checkpoint import save_checkpoint
                r['qemu_checkpoint']=save_checkpoint(session,remote,run/'checkpoint.vmstate')
                write_json(output/'checkpoint-reference.json',r['qemu_checkpoint'])
                from .observer_checkpoint import save_observer
                r['steps'].close()
                sources=r['steps'].sources() if isinstance(r['steps'],JournalChain) else [(str(r['steps'].path),len(r['steps']))]
                saved={k:v for k,v in r.items() if k!='steps'}
                payload=dict(kernel_sha256=EXPECTED,prepared=(before,loader,tables,mapping,h,c,data),
                    report=saved,memory=memory_policy,system=system,sony_hle=sony_hle,cpuid_hle=cpuid_hle,
                    prefix_steps=prefix_steps,step_sources=sources,previous_run=str(run))
                r['observer_checkpoint']=save_observer(run/'observer-state.pickle',payload,r['qemu_checkpoint'])
                write_json(output/'observer-resume.json',r['observer_checkpoint'])
            else:
                session.qmp('quit');session.proc.wait(timeout=3)
    except (ValueError,OSError,RuntimeError,RemoteError,KeyError) as exc:
        r['observer_error']=f'{type(exc).__name__}: {exc}'
        if remote and session.proc and session.proc.poll() is None:
            try:
                if not session.qmp('query-status')['running']:
                    r['observer_failure_registers']=remote.architectural_registers()
                    write_json(run/'observer-failure-state.json',dict(error=r['observer_error'],registers=r['observer_failure_registers']))
            except (OSError,ValueError,RuntimeError):pass
    finally:
        done.set();guard.join(timeout=1);session.close()
        if conn:conn.close()
        listener.close()
        r['steps'].close()
        if remote:
            remote.log.close();write_json(run/'gdb-transcript.json',remote.log)
    text=(run/'qemu-trace.log').read_text(errors='replace') if (run/'qemu-trace.log').exists() else ''
    kernel_trace=(run/'qemu-trace.log').read_bytes()[offset:].decode(errors='replace') if (run/'qemu-trace.log').exists() else ''
    r['kernel_exception_vectors']=[int(x,16) for x in re.findall(r'v=([0-9a-f]+) e=',kernel_trace)]
    r['trace_scope_offset_bytes']=offset;r['qemu_exit_code']=session.proc.poll() if session.proc else None
    r['original_unchanged']=sha256(KERNEL)==EXPECTED and KERNEL.stat().st_mtime_ns==before['mtime_ns']
    r['observer_wall_seconds']=round(time.monotonic()-(deadline-timeout_seconds),3)
    r['qemu_unchanged']=sha256(qemu)==r['qemu_sha256']
    if r.get('fast_prefix',{}).get('all_reference_native_writes_match_live_memory'):
        total=r['fast_prefix']['retired_original_prefix']+r['verified_instruction_count']+r.get('instrumented_batch_instructions',0)
        if r.get('instrumented_batch_instructions'):
            r['mixed_instruction_event_total']=total
            r['count_scope']='Same run: inferred prefix, RSP-verified suffix, QEMU icount batch events (may include REP internals or fault attempts); not a retired-instruction total'
        else:
            r['inferred_total_original_instructions']=total
            r['count_scope']='Same run: passively counted prefix plus RSP-verified suffix; not a full independently effect-verified count'
    elif r.get('instrumented_batch_instructions'):
        r['mixed_instruction_event_total']=r['verified_instruction_count']+r['instrumented_batch_instructions']
        r['count_scope']='One run: independently RSP-verified instructions excluding instrumented native batch; mixed events are not a retired-instruction total'
    write_json(run/'report.json',r)
    export_artifacts(run,output)
    return r
