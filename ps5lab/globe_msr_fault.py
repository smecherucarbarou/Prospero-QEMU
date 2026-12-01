"""One measured unsupported-MSR exception, without running its Sony handler."""
from .debugextn import MSR,interrupt_gate,validate_gp_frame
from .globe_entry_probe import walk
from .harness import ROOT,sha256
import json


def observe(remote,session,before,insn,dependency,system,memory,tables,*,suite_path=None):
    suite=json.loads((suite_path or ROOT/'evidence/globe700-msr/own-msr-suite.json').read_text())
    actual=sha256(session.argv[0])
    if not suite['passed'] or suite['cases'][0]['qemu_sha256']!=actual:raise ValueError('MSR fault behavior not measured on this QEMU')
    if before['rip']!=0xffffffff80a19e0f or dependency!=dict(reason='unmodeled-msr-contract',msr=MSR,mnemonic='wrmsr'):
        raise ValueError('Only the explicitly measured MSR frontier may execute')
    if before['rax']!=1 or before['rdx'] or before['rcx']!=MSR or insn.bytes.hex()!='0f30':raise ValueError('Different MSR input')
    address=system['idt_base']+13*16;memory.check(address,16)
    descriptor=remote.memory(address,16);gate=interrupt_gate(descriptor,13,system['idt_limit'])
    target=gate['target'];original=memory.read(target,1)
    if remote.memory(target,1)!=original:raise ValueError('Native handler bytes differ')
    stack=(before['rsp']&~15)-48;memory.check(stack,48,write=True)
    for at in (stack,stack+47):
        page=walk(tables,at)
        if not page['present'] or not page['steps'][-1]['entry']&2:raise ValueError('No writable native exception stack')
    baseline=remote.memory(stack,48)
    for at in (target,insn.address+insn.size):
        if remote.command(f'Z1,{at:x},1')!='OK':raise ValueError('Native fault observation breakpoint refused')
    status=remote.command('c');after=remote.architectural_registers()
    for at in (target,insn.address+insn.size):remote.command(f'z1,{at:x},1')
    if not status.startswith(('T05','S05')):raise ValueError('Unexpected MSR stop signal')
    frame=remote.memory(after['rsp'],48)
    verified=validate_gp_frame(before,after,frame,gate)
    return dict(stop_reason='verified-native-gp-before-handler',final_registers=after,
        native_msr_fault=dict(before=before,after=after,gate=gate,gate_address=address,
            frame_address=stack,frame_hex=frame.hex(),stack_before_hex=baseline.hex(),verified=verified,
            instruction_bytes_hex=insn.bytes.hex(),msr=MSR,value=1,
            actual_msr_write_succeeded=False,original_handler_first_byte=original.hex()),
        fault_writes=[dict(address=stack,bytes_hex=frame.hex())])
