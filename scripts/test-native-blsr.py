"""Differential BLSR checks using the existing authored loader and RSP Probe."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.boot import validate_profile
from ps5lab.harness import ROOT,sha256,tool,write_json
from ps5lab.lbr_probe import Probe
from ps5lab.globe_handoff_probe import decoder
from ps5lab.x86_effects import predict,verify


def build(output):
    output.mkdir(parents=True,exist_ok=False)
    m=validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    constants={k.upper():int(v) for k,v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base']>>39)&511,DMAP_PDPT=(m['dmap_base']>>30)&511,KERNEL_BYTES=0)
    cases=[]
    for bits in (32,64):
        for memory in (False,True):
            for source in (0,1,2,0x4000,1<<(bits-1),(1<<(bits-1))|1,(1<<bits)-1):
                cases.append((bits,memory,source))
    lines=['BITS 64','DEFAULT ABS','%include "layout.inc"','ORG KERNEL_VA',
           'times KERNEL_ENTRY-KERNEL_VA db 0','entry: jmp start','times 8-($-entry) db 0',
           'db "BLSRPR01"',f'dq cases_table, {len(cases)}, done',
           'start: mov eax,7','xor ecx,ecx','cpuid','mov [abs 0x60008],ebx']
    for n,(bits,memory,source) in enumerate(cases):
        initial=source if bits==64 else source|0xfedcba9800000000
        lines += [f'mov rax,{initial:#x}','mov [abs 0x60000],rax','push qword 0x8d7','popfq',
                  f'case_{n}: blsr '+('eax' if bits==32 else 'rax')+', '+
                  ('[abs 0x60000]' if memory else 'eax' if bits==32 else 'rax'),f'after_{n}: nop']
    lines += ['done: hlt','jmp done','cases_table:']
    lines += [f'dq case_{n},after_{n},{bits},{source:#x},{int(memory)}' for n,(bits,memory,source) in enumerate(cases)]
    source=output/'kernel.asm';source.write_text('\n'.join(lines)+'\n')
    commands=[]
    for asm,name in ((ROOT/'guest/smp/ap-start.asm','ap-start'),(source,'kernel'),(ROOT/'guest/boot/loader.asm','loader')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin',
              '-I',str(output)+'/', '-I',str(ROOT/'guest/smp')+'/',str(asm),'-o',str(output/(name+'.bin'))]
        subprocess.run(argv,check=True,capture_output=True,timeout=15);commands.append(argv)
        if name=='kernel':constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();at=raw.index(b'BLSRPR01')+8
    table,count,done=struct.unpack_from('<3Q',raw,at)
    rows=[struct.unpack_from('<5Q',raw,table-m['kernel_va']+n*40) for n in range(count)]
    write_json(output/'build.json',dict(commands=commands,kernel_va=m['kernel_va'],done=done,
        cases=rows,source_sha256={str(p):sha256(p) for p in (source,ROOT/'guest/boot/loader.asm',
            ROOT/'guest/smp/ap-start.asm',Path(__file__))}))
    return raw,m['kernel_va'],rows,done


def main():
    p=argparse.ArgumentParser();p.add_argument('--output',required=True,type=Path)
    p.add_argument('--qemu',type=Path,default=ROOT/'build/globe-sony-msr/qemu-system-x86_64-sony-xstate-aux.exe')
    args=p.parse_args();out=args.output.resolve();out.mkdir(parents=True,exist_ok=False)
    build_dir=ROOT/'build/native-blsr'/out.name
    raw,base,cases,done=build(build_dir);checked=[]
    with Probe(args.qemu,build_dir,'authored-native-blsr',cpu='EPYC') as probe:
        for pc,next_pc,bits,source,memory in cases:
            before=probe.stop_at(pc);code=probe.remote.memory(pc,15)
            insn=next(decoder().disasm(code,pc,count=1))
            assert insn.mnemonic=='blsr' and bytes(insn.bytes)==raw[pc-base:pc-base+insn.size]
            expected=predict(insn,before,probe.remote.memory)
            reads={(r['address'],len(bytes.fromhex(r['bytes_hex']))):bytes.fromhex(r['bytes_hex']) for r in expected['reads']}
            signal=probe.remote.command('s');after=probe.remote.architectural_registers()
            assert signal.startswith(('T05','S05')) and after['rip']==next_pc
            verify(insn,before,after,lambda at,n:reads[(at,n)],[])
            checked.append(dict(bits=bits,memory=bool(memory),source=source,bytes_hex=insn.bytes.hex(),
                                before=before,after=after,reads=expected['reads'],flags_mask=expected['flags_mask']))
        probe.stop_at(done)
        bmi_ebx=int.from_bytes(probe.remote.memory(0x60008,4),'little');assert bmi_ebx&8
        write_json(probe.run/'blsr-cases.json',checked)
        probe.session.qmp('quit');probe.session.proc.wait(timeout=5);assert probe.session.proc.returncode==0
        run=probe.run
    for source in (build_dir/'kernel.asm',build_dir/'build.json',run/'gdb-transcript.json',run/'qmp.json',run/'launch.json',run/'blsr-cases.json'):
        shutil.copyfile(source,out/source.name)
    result=dict(passed=True,raw_run=str(run),qemu_sha256=sha256(args.qemu),
                authored_blsr_steps=len(checked),measured_cpuid_7_ebx=bmi_ebx,
                sony_kernel_loaded=False,sony_instruction_credit=0,hle_interventions=0)
    write_json(out/'result.json',result);print(json.dumps(result))


if __name__=='__main__':main()
