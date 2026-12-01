"""Reconstruct the private bank save/restore contract from original opcodes."""
from collections import Counter
import gzip
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.harness import ROOT,sha256,write_json,tool
from ps5lab.msr_inventory import Flow,row

OUT=ROOT/'evidence/globe700-cpu-contract'
BUILD=ROOT/'build/globe-cpu-contract'


def load_inventory():
    path=OUT/'msr-inventory.json'
    return json.loads(path.read_bytes() if path.exists() else gzip.decompress(path.with_suffix('.json.gz').read_bytes()))


def main():
    assert sha256(KERNEL)==EXPECTED
    inventory=load_inventory();data=KERNEL.read_bytes();c=inspect_elf64(KERNEL)
    loads=[s for s in c['program_headers'] if s['type']==1];flow=Flow(data,loads)
    sites=inventory['sites'];ordered=sorted(sites,key=lambda r:r['rip'])
    bank=range(0xc0000110,0xc0000118)
    writes=[r for r in ordered if r['operation']=='write' and r['index']['constants'] and set(r['index']['constants'])&set(bank)]
    reads=[r for r in ordered if r['operation']=='read' and r['index']['constants'] and set(r['index']['constants'])&set(bank)]
    assert len(writes)==24 and len(reads)==384
    save_groups=[]
    for first in [r for r in reads if r['index']['constants']==[0xc0000110]]:
        n=ordered.index(first)
        group=ordered[n-2:n+8]
        assert [r['index']['constants'] for r in group]==[[0x1dd],[0x1de],*[[x] for x in bank]]
        slots=[]
        for j,r in enumerate(group):
            stores=[q for q in r['context']['after'] if q['mnemonic']=='mov' and
                    q['operands'].startswith('qword ptr [rsp + ')]
            assert stores
            expected=f'qword ptr [rsp + {0x90+j*8:#x}], rax'
            # Some stubs combine into EAX, others RAX; stored width is always 64.
            assert stores[0]['operands']==expected
            slots.append(dict(msr=r['index']['constants'][0],read_rip=r['rip'],
                              frame_offset=0x90+j*8,store_rip=stores[0]['rip']))
        save_groups.append(dict(first_bank_read=first['rip'],slots=slots,
            cpuid_guard_between_reads=False,expected_values='not established',
            static_only=first['rip']!=0xffffffff80452014))
    restores=[]
    for first in [r for r in writes if r['index']['constants']==[0xc0000110]]:
        group=[r for r in writes if first['rip']<=r['rip']<first['rip']+0x100]
        assert len(group)==8 and [r['index']['constants'][0] for r in group]==list(bank)
        guard=next(q for q in first['context']['before'] if q['mnemonic']=='test' and q['operands']=='dword ptr [rsp + 0x88], 8')
        branch=flow.instruction(guard['rip']+len(bytes.fromhex(guard['bytes_hex'])))
        assert branch.mnemonic=='je' and branch.operands[0].imm&((1<<64)-1)==group[-1]['rip']+2
        entries=[]
        for j,r in enumerate(group):
            # Five-instruction sequence: load full saved value; split into
            # EDX:EAX; select index; write. No reset value implied.
            start=r['rip']-0x19
            ins=[];at=start
            while at<=r['rip']:
                i=flow.instruction(at);ins.append(i);at+=i.size
            assert [i.mnemonic for i in ins]==['mov','mov','shr','movabs','wrmsr']
            assert ins[0].op_str==f'rax, qword ptr [rsp + {0xa0+j*8:#x}]'
            assert ins[1].op_str=='rdx, rax' and ins[2].op_str=='rdx, 0x20'
            assert ins[3].operands[1].imm==0xc0000110+j
            entries.append(dict(msr=0xc0000110+j,write_rip=r['rip'],load_rip=start,frame_offset=0xa0+j*8))
        restores.append(dict(guard_rip=guard['rip'],skip_branch=row(branch),
            guard='frame_flags at rsp+0x88 bit 3',entries=entries,runtime_executed=False))
    setter=decode_window(flow,0xffffffff8062a960,0xffffffff8062a974)
    assert [r['operands'] for r in setter if r['mnemonic'] in ('mov','or')]==[
        'rbp, rsp','rax, qword ptr [rdi + 0x460]','dword ptr [rax + 0x88], 8']
    refs=inventory['direct_contract_references']
    setter_calls=[r for r in refs if r['target']==0xffffffff8062a960]
    assert [r['rip'] for r in setter_calls]==[0xffffffff80d3d31d,0xffffffff80d3d761]
    control=[r for r in sites if r['index']['constants']==[0xc000010f]]
    assert len(control)==2 and all(r['operation']=='write' and r['write_value']['constants']==[1] for r in control)
    cpu_start,cpu_end,frontier=0xffffffff80a19c30,0xffffffff80a19e14,0xffffffff80a19e0f
    cfg=flow.analyze(cpu_start,cpu_end)
    # Independently walk the graph with the faulting WRMSR removed. No normal
    # return exists before it. Feature/vendor branches all converge at the tail.
    pending=[cpu_start];seen=set();returns=[]
    while pending:
        at=pending.pop()
        if at in seen or at==frontier:continue
        seen.add(at)
        i=cfg['instructions'][at]
        if i.mnemonic=='ret':returns.append(at)
        pending.extend(cfg['edges'][at])
    assert not returns and not cfg['escapes']
    # Recover the original trap switch from its actual signed-relative table.
    table_instruction=flow.instruction(0xffffffff80628d0c)
    assert table_instruction.mnemonic=='lea'
    table=table_instruction.address+table_instruction.size+table_instruction.operands[1].mem.disp
    trap_entries=[]
    for number in range(1,37):
        offset=struct.unpack('<i',flow.bytes(table+(number-1)*4,4))[0]
        trap_entries.append(dict(trap_number=number,destination=(table+offset)&((1<<64)-1)))
    assert trap_entries[9]['destination']==0xffffffff80628d27
    runtime=json.loads(gzip.decompress((ROOT/'evidence/globe700-lbr/execution/report.json.gz').read_bytes()))
    init_steps=[s for s in runtime['steps'] if cpu_start<=s['rip']<cpu_end]
    observed_memory=[]
    for step in init_steps:
        for read in step['reads']:
            at=read['address'];size=len(bytes.fromhex(read['bytes_hex']))
            producers=[]
            for previous in runtime['steps']:
                if previous is step:break
                for w in previous['writes_after']:
                    n=len(bytes.fromhex(w['bytes_hex']))
                    if w['address']<at+size and at<w['address']+n:
                        producers.append(dict(rip=previous['rip'],mnemonic=previous['mnemonic'],write=w))
            observed_memory.append(dict(consumer_rip=step['rip'],read=read,value=int.from_bytes(bytes.fromhex(read['bytes_hex']),'little'),
                prior_original_writers=producers[-8:]))
    independence=independent_decode(flow,sites)
    unresolved_review(sites,c)
    result=dict(schema='globe700-private-cpu-contract-v1',kernel_sha256=EXPECTED,
        diagnostic_save_groups=save_groups,bank_read_sites=len(reads),bank_write_sites=len(writes),
        conditional_restore_groups=restores,restore_flag_setter=setter,setter_direct_callers=setter_calls,
        setter_caller_conditions=[dict(call_rip=0xffffffff80d3d31d,test_rip=0xffffffff80d3d30e,
            condition='test byte [r15+0xb1],8; r15 is process argument; skip when zero'),
            dict(call_rip=0xffffffff80d3d761,test_rips=[0xffffffff80d3d718,0xffffffff80d3d74f],
            condition='test byte [rbx+0xb1],8; rbx=[gs:0]+8 process pointer; skip when zero')],
        control_write_sites=[dict(rip=r['rip'],index=0xc000010f,value=1,region=r['region_start']) for r in control],
        control_reads_or_disable_found=False,
        absence_of_other_indirect_accesses_proven=False,
        cpu_init=dict(start=cpu_start,end=cpu_end,write_rip=frontier,normal_return_without_write=returns,
            cpuid_or_vendor_guard_for_private_write=False,cfg_escapes=cfg['escapes'],
            selected_runtime_cpuid_in_function=sum(s['mnemonic']=='cpuid' for s in init_steps),
            actual_memory_inputs=observed_memory,
            callers=[r for r in refs if r['target']==cpu_start],
            original_value_producers=[row(cfg['instructions'][a]) for a in (0xffffffff80a19e03,0xffffffff80a19e08,0xffffffff80a19e0a)]),
        trap_debug_rearm=dict(trap_switch_table=table,entries=trap_entries,trace_trap_number=10,
            read_from_rip=0xffffffff80628d32,read_to_rip=0xffffffff80628d49,
            thread_last_branch_slots=[0x588,0x590],private_write_rip=0xffffffff80628d67,
            legacy_debugctl_write_rip=0xffffffff80628d75,runtime_observed=False),
        public_modern_bank_is_different=dict(control_bit=6,from_base=0xc0010300,to_base=0xc0010301,
            enable_feature='CPUID.80000022:EAX[1]; requires leaf in advertised range'),
        established_software_contract=['Eight 64-bit fields are read into every identified extended diagnostic save sequence',
            'Three return paths can write full saved fields back when frame flag bit3 is set',
            'A real Sony routine sets bit3 through thread->frame, with two direct conditional callers',
            'C000010F=1 is unconditional on normal CPU-init return paths and reissued in trap10 alongside legacy LBR enable'],
        unknown_hardware_contract=['Bank value interpretation','Reset values','Writable bit masks','Exception/debug update rules',
            'Feature availability and access permissions','Causal relation between bit0 and the eight registers'],
        independent_disassembler=independence,new_sony_execution=False)
    write_json(OUT/'private-contract.json',result)
    # Entire functions, with address-only names where symbols are not proven.
    windows=[('cpu-init',cpu_start,cpu_end),('trap-dispatch',0xffffffff80628ba0,0xffffffff80629520),
        ('restore-flag-setter',0xffffffff8062a960,0xffffffff8062a974),
        ('restore-flag-caller-1',0xffffffff80d3d260,0xffffffff80d3d4a0),
        ('restore-flag-caller-2',0xffffffff80d3d4a0,0xffffffff80d3d7d0),
        ('gp-save-and-sysret',0xffffffff80451fb0,0xffffffff80452710),
        ('iret-and-syscall',0xffffffff804551f0,0xffffffff804559d1),
        ('crash-branch-printer',0xffffffff80629520,0xffffffff80629820)]
    for name,start,end in windows:
        rows=decode_window(flow,start,end)
        (OUT/(name+'.txt')).write_text('\n'.join(f"{r['rip']:016x}: {r['bytes_hex']:24} {r['mnemonic']} {r['operands']}" for r in rows)+'\n',encoding='utf-8')
    print(json.dumps(dict(save_groups=len(save_groups),restore_groups=len(restores),setter_callers=len(setter_calls),
                         bank_reads=len(reads),bank_writes=len(writes),independent_sites=independence['sites_verified'])))


def decode_window(flow,start,end):
    rows=[];at=start
    while at<end:
        i=flow.instruction(at)
        if i is None:break
        rows.append(row(i));at+=i.size
    return rows


def unresolved_review(sites,contract):
    # Manual formulas are kept separate from the abstract interpreter's finite
    # sets. In particular, an unbounded helper cannot be excluded as a possible
    # private-MSR access just because none of its direct callers has a literal.
    formulas={
        0xffffffff80494b40:('ECX=EDI','generic safe RDMSR helper; per-thread fault-fixup pointer installed at gs:[0x20]+0x108'),
        0xffffffff80494b80:('ECX=EDI; EDX:EAX=RSI','generic safe WRMSR helper; same per-thread fault fixup'),
        0xffffffff80771ba0:('ECX=(0xC0010064+R13) mod 2^32','P-state-style array; R13 compared with runtime [R9+0x148]'),
        0xffffffff8078c0b0:('ECX=(EDI>>5)+0x820','APIC bitmap MSR only on global-flag branch; alternate path uses memory'),
        0xffffffff807f2330:('ECX=0x268..0x26F, or 0x200+2*i / 0x201+2*i','fixed/variable MTRR loops; index spilled at rbp-0x2c; variable count from runtime descriptor'),
        0xffffffff807f2990:('ECX=0x268..0x26F, or 0x200+2*i / 0x201+2*i','MTRR read/modify/write; constant starts at 807f2fd0 and 807f32e3'),
        0xffffffff80805f90:('ECX=(0xC0010231+2*R12) mod 2^32','indexed performance-like register; -1 sentinel bypass; earlier switch not resolved by generic CFG'),
        0xffffffff80806b50:('ECX=(0xC0010230+2*index) mod 2^32','index via stack slot rbp-0x38 or R14; runtime source retained'),
        0xffffffff80806cb0:('ECX=2*EDI+(EDI<=3 ? 0xC0010240 : 0xC0010188)','indexed performance-like write; signed comparison; entry -1 sentinel separately handled'),
        0xffffffff80806f60:('ECX=2*EDI+(EDI<=3 ? 0xC0010241 : 0xC0010189)','paired indexed write; signed comparison; entry -1 sentinel separately handled'),
        0xffffffff80807010:('ECX=2*R14+(R14<=3 ? 0xC0010241 : 0xC0010189)','paired indexed read; unsigned comparison; caller/runtime bounds not fully solved'),
        0xffffffff80807310:('ECX=(0xC0010231+2*R14) mod 2^32','R14 comes from entry RSI; several lock/CPU-number branches'),
        0xffffffff809cc760:('ECX=RSI+0x41D / 0x41E / 0x41F; RSI starts -0x1C and increases by 4','MCA-style status/address/misc loop; first values 0x401/0x402/0x403'),
        0xffffffff80a88a40:('ECX=(0xC0010064+R15) mod 2^32','P-state-style array; loop compares R15 with 8'),
        0xffffffff80b39c20:('ECX=RSI-1 or RSI; RSI starts 0x405 and increases by 4 until 0x41D','MCA-style control/status initialization; separate bank0 constants 0x400/0x401'),
        0xffffffff80b3a110:('ECX=R12 / R12+1 / R12+2; R12 starts 0x401 and increases by 4 until 0x41D','MCA-style status/address/misc and write-zero to status'),
    }
    records=[]
    for r in sites:
        if r['index']['constants'] is not None:continue
        formula,context=formulas.get(r['region_start'],('not recovered','explicitly unresolved'))
        entry=r['region_start']
        refs=[dict(target=x['target'],type=x['type']) for x in contract['relocations'] if x['addend']&((1<<64)-1)==entry]
        records.append(dict(rip=r['rip'],operation=r['operation'],region=entry,
            formula=formula,manual_context=context,original_index_sources=r['index']['sources'],
            relocation_references_to_helper=refs,
            finite_index_proof=False,private_index_exclusion_proven=False))
    assert all(r['manual_context']!='explicitly unresolved' for r in records)
    write_json(OUT/'unresolved-index-review.json',dict(sites=records,
        claim='All unresolved sites inspected and given operand-level formulas; arbitrary runtime/helper inputs remain unbounded',
        absence_of_other_private_accesses_proven=False))


def independent_decode(flow,sites):
    selected=[r for r in sites if r['related'] or r['related'] is None]
    intervals=[]
    for r in selected:
        ctx=r['context'];end=ctx['after'][-1] if ctx['after'] else r
        intervals.append((ctx['before'][0]['rip'],end['rip']+len(bytes.fromhex(end['bytes_hex']))))
    merged=[]
    for a,b in sorted(intervals):
        if merged and a<=merged[-1][1]:merged[-1]=(merged[-1][0],max(merged[-1][1],b))
        else:merged.append((a,b))
    objdump=tool('objdump',[]);BUILD.mkdir(parents=True,exist_ok=True)
    decoded={};windows=[]
    for n,(a,b) in enumerate(merged):
        path=BUILD/f'window-{n}.bin';path.write_bytes(flow.bytes(a,b-a))
        p=subprocess.run([objdump,'-D','-w','-b','binary','-m','i386:x86-64','-M','intel',
            f'--adjust-vma={a}',str(path)],capture_output=True,check=True,timeout=20)
        output=p.stdout.decode()
        for line in output.splitlines():
            match=re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s*([a-z][a-z0-9]*)',line)
            if match:decoded[int(match[1],16)]=(bytes.fromhex(match[2]).hex(),match[3])
        windows.append(dict(start=a,end=b,sha256=sha256(path)))
        (BUILD/f'window-{n}.txt').write_text(output,encoding='utf-8')
    for r in selected:
        assert decoded.get(r['rip'])==(r['bytes_hex'],r['mnemonic']),(hex(r['rip']),decoded.get(r['rip']))
    return dict(tool=objdump,tool_sha256=sha256(objdump),sites_verified=len(selected),
        windows=windows,method='GNU objdump independent instruction boundaries, opcodes and mnemonics for every relevant or unresolved site',
        no_hardware_semantics_inferred=True)


if __name__=='__main__':main()
