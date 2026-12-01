"""Bounded observation of the genuine handler after a real delivered #GP.

The previous process exited. Re-enter via the unchanged boot and real WRMSR
fault; never load a checkpoint, set registers or construct a guest trap frame.
"""
import gzip
import json
from .harness import ROOT,sha256,write_json
from .elf_contract import inspect_elf64
from .globe_entry_probe import KERNEL,EXPECTED,walk
from .globe_handoff_probe import decoder,instruction
from .globe_preload_probe import memory_factory,system_context
from .globe_msr_fault import observe as first_fault
from .debugextn import interrupt_gate,validate_gp_frame
from .x86_effects import Dependency,predict,verify

OUT=ROOT/'evidence/globe700-handler'
ENTRY=0xffffffff804b67a0
FIRST_READ=0xffffffff80451fe1
LIMIT=128


def baseline():
    path=ROOT/'evidence/globe700-msr/sony-fault/report.json.gz'
    report=json.loads(gzip.decompress(path.read_bytes()));h=report['handoff']
    memory=memory_factory(inspect_elf64(KERNEL),KERNEL.read_bytes(),h['words'],h['plan'])
    system=system_context()
    for step in report['steps']:
        for w in step['writes_after']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        for change in step.get('system_effects',[]):
            if change['kind'] in ('gdt','idt'):
                system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
    for w in report['fault_writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
    return report,memory,system


def preflight():
    assert sha256(KERNEL)==EXPECTED
    report,memory,system=baseline();state=dict(report['final_registers']);md=decoder();trace=[]
    for _ in range(LIMIT):
        try:
            i=instruction(md,memory.loads,memory.data,state['rip']);effect=predict(i,state,memory.read,system_state=system)
            for w in effect['writes']:memory.check(w['address'],len(bytes.fromhex(w['bytes_hex'])),True)
        except Dependency as exc:stop=dict(rip=state['rip'],**exc.detail);break
        for w in effect['writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        trace.append(dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str));state=effect['after']
    else:raise ValueError('Handler preflight exceeded bound')
    assert len(trace)==8 and stop==dict(rip=FIRST_READ,reason='unmodeled-msr-contract',msr=0x1dd,mnemonic='rdmsr')
    OUT.mkdir(parents=True,exist_ok=True)
    write_json(OUT/'preflight.json',dict(scope='Offline effect model only, not execution evidence',
        baseline_instructions=15806,handler_instruction_budget=LIMIT,modeled_handler_instructions=trace,
        expected_stop=stop,modeled_registers=state,initial_hardware_frame=report['native_msr_fault'],
        replay_into_guest=False,qemu_cpu_modified=False))
    return trace,stop


def validate_partial_frame(first,raw):
    import struct
    if len(raw)!=0x110:raise ValueError('Wrong Sony partial trap-frame size')
    if raw[0xe0:]!=bytes.fromhex(first['frame_hex']):raise ValueError('Original hardware frame changed before dispatch')
    before=first['after']
    for offset,register in ((0x10,'rdx'),(0x18,'rcx'),(0x30,'rax')):
        if struct.unpack_from('<Q',raw,offset)[0]!=before[register]:raise ValueError('Original register not preserved in partial trap frame')
    if struct.unpack_from('<I',raw,0x78)[0]!=9 or struct.unpack_from('<Q',raw,0x80)[0]!=0:
        raise ValueError('Wrong native trap classification/address')
    return dict(software_trap_type=9,hardware_vector=13,original_cpu_frame_preserved=True,
        saved_registers=['rdx','rcx','rax'],full_software_frame_initialized=False,
        saved_fault_rip_unchanged=first['before']['rip'])


def nested_fault(remote,before,insn,system,memory,tables,*,suite_path=None,qemu=None,
                 expected_rip=FIRST_READ,expected_msr=0x1dd):
    suite=json.loads((suite_path or OUT/'diagnostic-suite.json').read_text());case=suite['cases'][0]
    if not suite['passed'] or not case['strict'] or case['qemu_sha256']!=sha256(qemu or ROOT/'build/qemu-display/qemu-system-x86_64.exe'):
        raise ValueError('Handler RDMSR behavior not independently measured')
    if before['rip']!=expected_rip or before['rcx']!=expected_msr or insn.bytes.hex()!='0f32':raise ValueError('Only measured handler read admitted')
    if not any(r['msr']==expected_msr and r['operation']==0 and r['gp_count']==1 for r in case['rows']):raise ValueError('No #GP evidence for diagnostic RDMSR')
    at=system['idt_base']+13*16;memory.check(at,16);descriptor=remote.memory(at,16)
    gate=interrupt_gate(descriptor,13,system['idt_limit']);assert gate['target']==ENTRY
    stack=(before['rsp']&~15)-48;memory.check(stack,48,True)
    for address in (stack,stack+47):
        page=walk(tables,address)
        if not page['present'] or not page['steps'][-1]['entry']&2:raise ValueError('No native nested-exception stack')
    old=remote.memory(stack,48)
    for address in (ENTRY,insn.address+insn.size):assert remote.command(f'Z1,{address:x},1')=='OK'
    signal=remote.command('c');after=remote.architectural_registers()
    for address in (ENTRY,insn.address+insn.size):remote.command(f'z1,{address:x},1')
    if not signal.startswith(('T05','S05')):raise ValueError('Unexpected nested-exception stop')
    frame=remote.memory(after['rsp'],48);verified=validate_gp_frame(before,after,frame,gate)
    return dict(before=before,after=after,gate=gate,gate_address=at,frame_address=stack,frame_hex=frame.hex(),
                stack_before_hex=old.hex(),verified=verified,msr=expected_msr,instruction_bytes_hex='0f32',
                handler_reentry_instructions_executed=0)


def observe(remote,session,before,insn,dependency,system,memory,tables):
    result=first_fault(remote,session,before,insn,dependency,system,memory,tables)
    reference,_,_=baseline()
    if result['native_msr_fault']!=reference['native_msr_fault']:raise ValueError('Delivered exception differs from historical architectural state')
    for w in result['fault_writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
    state=dict(result['final_registers']);md=decoder();steps=[]
    result.update(handler_steps=steps,handler_verified_instruction_count=0,handler_instruction_budget=LIMIT,
                  handler_iretq_executed=False,handler_returned=False,handler_panic_observed=False,
                  handler_debugger_entry_observed=False)
    for _ in range(LIMIT):
        cache={}
        def read(at,size):
            memory.check(at,size)
            for address in (at,at+size-1):
                if not walk(tables,address)['present']:raise Dependency('unmapped-handler-read',address=at,size=size)
            value=remote.memory(at,size);cache[(at,size)]=value;return value
        i=instruction(md,memory.loads,memory.data,state['rip'])
        if remote.memory(i.address,i.size)!=bytes(i.bytes):raise ValueError('Original handler opcode differs')
        try:
            effect=predict(i,state,read,system_state=system)
            for w in effect['writes']:
                at=w['address'];size=len(bytes.fromhex(w['bytes_hex']));memory.check(at,size,True)
                for address in (at,at+size-1):
                    page=walk(tables,address)
                    if not page['present'] or not page['steps'][-1]['entry']&2:raise Dependency('unmapped-handler-write',address=at,size=size)
        except Dependency as exc:
            result['handler_dependency']=dict(rip=state['rip'],**exc.detail)
            if exc.detail==dict(reason='unmodeled-msr-contract',msr=0x1dd,mnemonic='rdmsr') and state['rip']==FIRST_READ:
                nested=nested_fault(remote,state,i,system,memory,tables)
                result.update(nested_handler_fault=nested,stop_reason='verified-nested-gp-before-handler-reentry',final_registers=nested['after'])
                result['fault_writes'].append(dict(address=nested['frame_address'],bytes_hex=nested['frame_hex']))
            else:result.update(stop_reason='handler-stopped-before-unexplained-dependency',final_registers=state)
            break
        old=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        signal=remote.command('s');after=remote.architectural_registers()
        if not signal.startswith(('T05','S05')):raise ValueError('Unexpected handler stop')
        writes=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        verify(i,state,after,lambda at,n:cache[(at,n)],writes,system_state=system)
        steps.append(dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str,before=state,after=after,
                          reads=effect['reads'],writes_before=old,writes_after=writes,flags_mask=effect['flags_mask'],retired=True))
        for w in writes:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        result['handler_verified_instruction_count']+=1;state=after
    else:result.update(stop_reason='finite-handler-instruction-limit',final_registers=state)
    first=result['native_msr_fault'];frame_at=first['frame_address']
    result['initial_cpu_frame_final_hex']=remote.memory(frame_at,48).hex()
    result['partial_trapframe_address']=frame_at-0xe0
    result['partial_trapframe_hex']=remote.memory(frame_at-0xe0,0x110).hex()
    result['partial_trapframe_verified']=validate_partial_frame(first,bytes.fromhex(result['partial_trapframe_hex']))
    return result
