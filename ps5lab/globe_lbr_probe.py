"""Bounded genuine Sony diagnostics with the separately tested LBR subset.

LBR starts disabled and the verified bootstrap never enables it. Thus its reset
records remain zero; the observer does not synthesize a branch history or MSR
value for any Sony-private register. Two handler entries are admitted, followed
by a stop before the third entry, to establish the recursive dependency.
"""
import json

from .harness import ROOT,sha256,write_json
from .globe_entry_probe import KERNEL,EXPECTED,walk
from .globe_handoff_probe import decoder,instruction
from .globe_handler_probe import baseline,validate_partial_frame,nested_fault
from .globe_msr_fault import observe as first_fault
from .x86_effects import Dependency,predict,verify

OUT=ROOT/'evidence/globe700-lbr'
QEMU=ROOT/'build/globe-lbr/qemu-system-x86_64.exe'
PRIVATE_READ=0xffffffff80452014
RESET_BANK={n:0 for n in (0x1d9,0x1db,0x1dc,0x1dd,0x1de)}


def require_evidence():
    assert sha256(KERNEL)==EXPECTED
    for name in ('history-suite-v6.json','unknown-sony-suite.json','feature-disabled-suite.json','ordinary-x86.json'):
        report=json.loads((OUT/name).read_text());assert report['passed'],name
        if 'qemu_sha256' in report:assert report['qemu_sha256']==sha256(QEMU)
        for c in report.get('cases',[]):assert c['qemu_sha256']==sha256(QEMU)
    old=ROOT/'evidence/globe700-preload';new=OUT/'profiles'
    a=json.loads((old/'cpuid-hypervisor-profile.json').read_text())
    b=json.loads((new/'cpuid-hypervisor-profile.json').read_text())
    assert a['rows']==b['rows'] and a['measured_state']==b['measured_state']
    assert b['qemu_sha256']==sha256(QEMU)
    a=json.loads((old/'ram-report.json').read_text());b=json.loads((new/'ram-report.json').read_text())
    assert a['e820_sha256']==b['e820_sha256'] and a['e820']==b['e820']
    assert b['qemu_sha256']==sha256(QEMU)


def preflight():
    require_evidence();report,memory,system=baseline();state=dict(report['final_registers'])
    system['_legacy_lbr']=dict(RESET_BANK);md=decoder();trace=[]
    for _ in range(128):
        i=instruction(md,memory.loads,memory.data,state['rip'])
        try:effect=predict(i,state,memory.read,system_state=system)
        except Dependency as exc:
            stop=dict(rip=state['rip'],**exc.detail);break
        for w in effect['writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        trace.append(dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str))
        state=effect['after']
    else:raise ValueError('Handler preflight exceeds bound')
    assert len(trace)==18 and stop==dict(rip=PRIVATE_READ,reason='unmodeled-msr-contract',msr=0xc0000110,mnemonic='rdmsr')
    result=dict(execution_evidence=False,trace=trace,stop=stop,handler_entries_budget=2,
                qemu_sha256=sha256(QEMU),legacy_reset_bank=RESET_BANK,
                proof='Measured reset zeros; no DebugCtl access in the verified bootstrap; no private MSR values supplied')
    write_json(OUT/'handler-preflight.json',result);return result


def handler_steps(remote,state,system,memory,tables):
    md=decoder();steps=[]
    for _ in range(128):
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
        except Dependency as exc:return steps,state,i,dict(rip=state['rip'],**exc.detail)
        old=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        signal=remote.command('s');after=remote.architectural_registers()
        if not signal.startswith(('T05','S05')):raise ValueError('Unexpected handler stop')
        writes=[dict(address=w['address'],bytes_hex=remote.memory(w['address'],len(bytes.fromhex(w['bytes_hex']))).hex()) for w in effect['writes']]
        verify(i,state,after,lambda at,n:cache[(at,n)],writes,system_state=system)
        item=dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str,before=state,after=after,
                  reads=effect['reads'],writes_before=old,writes_after=writes,flags_mask=effect['flags_mask'],retired=True)
        if i.mnemonic=='rdmsr':
            item['diagnostic_msr']=state['rcx'];item['diagnostic_value']=(after['rdx']<<32)|after['rax']
        steps.append(item)
        for w in writes:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        state=after
    raise ValueError('Handler instruction budget exhausted')


def observe(remote,session,before,insn,dependency,system,memory,tables):
    require_evidence()
    result=first_fault(remote,session,before,insn,dependency,system,memory,tables,suite_path=OUT/'unknown-sony-suite.json')
    reference,_,_=baseline()
    assert result['native_msr_fault']==reference['native_msr_fault']
    for w in result['fault_writes']:memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
    system['_legacy_lbr']=dict(RESET_BANK);state=result['final_registers'];partial=[]
    for entry in range(2):
        origin=result['native_msr_fault'] if entry==0 else result['nested_handler_fault']
        steps,state,i,dependency=handler_steps(remote,state,system,memory,tables)
        assert len(steps)==18 and dependency==dict(rip=PRIVATE_READ,reason='unmodeled-msr-contract',msr=0xc0000110,mnemonic='rdmsr')
        field='handler' if entry==0 else 'nested_handler'
        result[field+'_steps']=steps;result[field+'_verified_instruction_count']=len(steps)
        result[field+'_dependency']=dependency
        # These bytes were stored by the original handler, not host writes.
        at=origin['frame_address']-0xe0;raw=remote.memory(at,0x110)
        checked=validate_partial_frame(origin,raw)
        assert raw[0x90:0xa0]==bytes(16)
        partial.append(dict(address=at,bytes_hex=raw.hex(),verified=checked,
                            lastint_from_offset=0x90,lastint_to_offset=0x98,diagnostics_both_zero=True))
        fault=nested_fault(remote,state,i,system,memory,tables,suite_path=OUT/'unknown-sony-suite.json',
                           qemu=QEMU,expected_rip=PRIVATE_READ,expected_msr=0xc0000110)
        key='nested_handler_fault' if entry==0 else 'recursive_handler_fault'
        result[key]=fault
        w=dict(address=fault['frame_address'],bytes_hex=fault['frame_hex'])
        result['fault_writes'].append(w);memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        state=fault['after']
    result.update(stop_reason='verified-private-msr-recursion-before-third-handler-entry',final_registers=state,
        handler_iretq_executed=False,handler_returned=False,handler_panic_observed=False,handler_debugger_entry_observed=False,
        handler_partial_frames=partial,handler_entries_executed=2,third_handler_entry_instructions_executed=0,
        initial_cpu_frame_final_hex=remote.memory(result['native_msr_fault']['frame_address'],48).hex(),
        legacy_lbr_observer_state=dict(RESET_BANK),original_wrmsr_retried=False,original_wrmsr_skipped=False,
        implementation_scope='Opt-in limited AMD legacy LBR approximation; BTF/SMM/SVM/task contexts excluded')
    assert result['initial_cpu_frame_final_hex']==result['native_msr_fault']['frame_hex']
    return result
