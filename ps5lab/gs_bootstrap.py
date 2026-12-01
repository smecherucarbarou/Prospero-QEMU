"""Recompute the bootstrap diagnosis from captured execution, not success flags."""
import json
import re
import struct
import subprocess
from pathlib import Path
from .harness import sha256,tool,write_json
from .sony_experiment import CAPTURE_HASH,VA,ENTRY,verify_observation


def walk(tables, cr3, address):
    """Read an actual LA48 table capture; physical addresses, not guest VAs."""
    if address >> 47 not in (0,0x1ffff):
        return dict(canonical=False,translated=False)
    table=cr3 & 0xffffffffff000; entries=[]
    for level,shift in ((4,39),(3,30),(2,21),(1,12)):
        slot=table+((address>>shift)&511)*8
        if not 0x80000 <= slot <= 0x8b000-8: raise ValueError('Page walk outside captured tables')
        value=struct.unpack_from('<Q',tables,slot-0x80000)[0]
        entries.append(dict(level=level,slot=slot,value=value))
        if not value&1:return dict(canonical=True,translated=False,entries=entries)
        if level==1 or level in (2,3) and value&0x80:
            mask=(1<<shift)-1
            return dict(canonical=True,translated=True,entries=entries,
                physical=(value&0xffffffffff000&~mask)|(address&mask),page_bytes=1<<shift)
        table=value&0xffffffffff000
    raise ValueError('Unfinished page walk')


def cpu_state(text):
    values={k.lower():int(v,16) for k,v in re.findall(
        r'\b(RAX|RBX|RCX|RDX|RSI|RDI|RBP|RSP|R(?:[89]|1[0-5])|RIP|RFL|CR[0234]|EFER)\s*=([0-9a-f]+)',text)}
    for name,selector,base in re.findall(r'\b(ES|CS|SS|DS|FS|GS)\s*=([0-9a-f]+) ([0-9a-f]+)',text):
        values[name.lower()]=int(selector,16);values[name.lower()+'_base']=int(base,16)
    required=['rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*(f'r{i}' for i in range(8,16)),
        'rip','rfl','cr0','cr2','cr3','cr4','efer','cs','ss','ds','es','fs','gs','fs_base','gs_base']
    if any(n not in values for n in required):raise ValueError('Incomplete CPU state')
    return values


def analyze(run):
    run=Path(run)
    read=lambda name:json.loads((run/name).read_text())
    observation=read('entry-observation.json'); report=read('report.json'); history=read('bootstrap-history.json')
    if not verify_observation(observation,report)['passed']:raise ValueError('Phase 11 execution proof invalid')
    if sha256(run/'kernel.bin')!=CAPTURE_HASH or sha256(run/'relocated-capture.bin')!=CAPTURE_HASH:
        raise ValueError('Original/relocated capture differs')
    trace=(run/'qemu-trace.log').read_text()
    decoded={int(a,16):bytes.fromhex(b) for a,b in re.findall(r'0x([0-9a-f]+):\s*\nOBJD-T: ([0-9a-f]+)',trace)}
    states=[cpu_state(m.group(1)) for m in re.finditer(
        r'^Trace 0: [^\n]+\n(.*?^EFER=[0-9a-f]+[^\n]*\n)',trace,re.M|re.S)]
    snapshots={s['label']:s for s in history['snapshots']}
    snapshots_regs={k:v['registers'] for k,v in snapshots.items()}
    if states[0]['rip']!=ENTRY or states[-1]['rip']!=0xffffffff9ea9263d:
        raise ValueError('Incomplete instruction history')
    # No reached instruction changes either GS base. The inactive base is read
    # directly at stops and propagated only after this instruction audit passes.
    ndisasm=tool('ndisasm',[])
    records=[]
    with (run/'kernel.bin').open('rb') as source:
        for index,state in enumerate(states):
            address=state['rip'];code=decoded[address]
            source.seek(address-VA)
            if not code or len(code)>15 or source.read(len(code))!=code:raise ValueError('Non-original instruction')
            disassembly=subprocess.check_output([ndisasm,'-b','64','-w','-o',str(address),'-'],input=code).decode().strip()
            if len(disassembly.splitlines())!=1 or 'db ' in disassembly:raise ValueError('Not exactly one decoded instruction')
            mnemonic=disassembly.split(None,2)[2]
            if re.search(r'\b(wrmsr|swapgs|wrgsbase|lgdt|iretq|sysret|syscall|int)\b',mnemonic):
                raise ValueError('GS/entry state change requires separate audit')
            if re.match(r'(mov|pop|lgs)\s+gs\b',mnemonic):raise ValueError('GS selector changed')
            if any(s['registers']['k_gs_base']!=0 for s in history['snapshots']):raise ValueError('Inactive GS changed')
            state['k_gs_base']=0
            records.append(dict(index=index+1,registers=state,bytes_hex=code.hex(),instruction=mnemonic,
                source_bytes_match=True,retired=index<len(states)-1,
                kernel_gs_base_evidence='RSP snapshots and absence of a reached base-changing instruction'))
    tables=(run/'bootstrap-tables.bin').read_bytes();final=(run/'fault-tables.bin').read_bytes()
    if sha256(run/'fault-tables.bin')!=history['fault_tables_sha256']:raise ValueError('Fault tables changed')
    if any((a&~0x60)!=(b&~0x60) for a,b in zip(struct.unpack('<5632Q',tables),struct.unpack('<5632Q',final))):
        raise ValueError('Paging changed beyond architectural accessed/dirty bits')
    translations={f'{address:016x}':walk(final,states[-1]['cr3'],address) for address in (
        0,ENTRY,states[-1]['rsp'],0xffffffffa199b098,0xffff8e775ff65780,0xffff8e7745201a40,0xf000ff53f00103cf)}
    if translations['0000000000000000'].get('physical')!=0:raise ValueError('Zero is not identity mapped')
    if (run/'physical-zero.bin').read_bytes()[:8].hex()!=history['gs_operand_hex']:
        raise ValueError('Physical/linear GS operand differs')
    producer=snapshots_regs['before-gs-load']; consumer=snapshots_regs['before-failing-inc']
    changes={k:(producer[k],consumer[k]) for k in producer if producer[k]!=consumer[k]}
    if set(changes)!={'rip','rax'} or consumer['rax']!=int.from_bytes(bytes.fromhex(history['gs_operand_hex']),'little'):
        raise ValueError('GS producer transition differs')
    if producer['gs_base'] or producer['k_gs_base'] or producer['fs_base']:raise ValueError('Unexpected GS state')
    faults=re.findall(r'v=([0-9a-f]+) e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)',trace)
    if faults!=[('0d','0000','ffffffff9ea9263d'),('08','0000','ffffffff9ea9263d')]:
        raise ValueError('Earliest exception differs')
    fault_text=trace.split('v=0d ',1)[1]
    exception=cpu_state(fault_text.split('check_exception',1)[0]);exception['k_gs_base']=0
    # Normalize monitor RFL spelling, then independently compare pre-fault state.
    for k,v in exception.items():
        if k in states[-1] and states[-1][k]!=v:raise ValueError('Exception state differs from failing consumer')
    call_stack=[]
    for before,after in zip(records,records[1:]):
        rip=before['registers']['rip']; op=before['instruction'];next_rip=after['registers']['rip']
        fallthrough=rip+len(bytes.fromhex(before['bytes_hex']))
        if op.startswith(('call 0x','jmp 0x')):
            expected=int(op.split()[1],16)
            if op.startswith('call '):call_stack.append(fallthrough)
        elif op.startswith('jz 0x'):
            expected=int(op.split()[1],16) if before['registers']['rfl']&0x40 else fallthrough
        elif op=='ret':
            if not call_stack:raise ValueError('Return without a captured call')
            expected=call_stack.pop()
        else: expected=fallthrough
        if next_rip!=expected:raise ValueError('Missing/reordered instruction in CPU history')
    for snapshot in history['snapshots']:
        table_record=snapshot.get('page_tables',{})
        if snapshot['registers']['cr0']&(1<<31):
            if 'file' not in table_record or sha256(run/table_record['file'])!=table_record['sha256']:
                raise ValueError('Snapshot lacks hash-verified page tables')
    relevant=[]
    for label in ('handoff_memory','producer_memory'):
        for address,raw in history[label].items():
            address=int(address,16)
            if VA<=address<VA+103546880:
                with (run/'kernel.bin').open('rb') as source:
                    source.seek(address-VA)
                    if source.read(len(bytes.fromhex(raw))).hex()!=raw:raise ValueError('Live read differs from original snapshot')
            relevant.append(dict(stage=label,address=address,bytes_hex=raw))
    # Static, byte-verified later initializer: these instructions were NOT reached.
    with (run/'kernel.bin').open('rb') as source:
        source.seek(0xffffffff9edf8a67-VA);later=source.read(0x36)
    later_disassembly=subprocess.check_output([ndisasm,'-b','64','-w','-o',str(0xffffffff9edf8a67),'-'],input=later).decode()
    result=dict(passed=True,run_dir=str(run),instruction_attempts=len(records),retired_before_first_fault=len(records)-1,
        full_history=records,exception=exception,snapshots=history['snapshots'],memory_reads=relevant,translations=translations,
        gs_producer=dict(rip=producer['rip'],before_rax=producer['rax'],after_rax=consumer['rax'],
            linear=0,physical=0,operand_hex=history['gs_operand_hex'],changed_registers=changes),
        effective_fault_address=(consumer['rax']+0x47c)&((1<<64)-1),
        paging_changed_only_accessed_dirty=True,later_initializer_disassembly=later_disassembly,
        limitations=['Inactive GS between stops is established by instruction audit, not printed by passive CPU log',
            'No original cold-boot data image or complete captured CPU/heap/platform context is available',
            'Nonzero captured global selects the reached allocation path; its proper cold-boot value is not established'])
    write_json(run/'bootstrap-analysis.json',result)
    return result
