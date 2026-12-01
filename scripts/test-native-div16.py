"""Differential division/POPCNT checks with the existing authored loader/Probe."""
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
    unsigned=[(0,1),(4,3),(0xffff,1),(0x1ffff,0x101),(0xfffeffff,0xffff)]
    signed=[(-7,3),(7,-3),(-7,-3),(32767,1),(-32768,1),(65535,-3)]
    cases=[(op,mem,n,d) for op,values in (('div',unsigned),('idiv',signed)) for mem in (False,True) for n,d in values]
    cases += [('popcnt',mem,source,bits) for bits in (16,32,64) for mem in (False,True)
              for source in (0,1,0x8001,(1<<bits)-1)]
    cases += [('pdep',False,source,mask) for source,mask in
              ((0,0),(0xffff,0),(0,0xffff),(1,1<<63),(0x1234,0x5555555555555555),
               (0xffffffffffffffff,0x8000000000000001),(0x123456789abcdef0,0xffffffffffffffff))]
    cases += [('bsf',mem,source,64) for mem in (False,True) for source in (1,0x10,1<<63,0x8000000000000080)]
    lines=['BITS 64','DEFAULT ABS','%include "layout.inc"','ORG KERNEL_VA',
           'times KERNEL_ENTRY-KERNEL_VA db 0','entry: jmp start','times 8-($-entry) db 0',
           'db "DIV16P01"',f'dq cases_table, {len(cases)}, done','start:']
    for index,(op,memory,n,d) in enumerate(cases):
        if op=='pdep':
            lines += ['mov rax,0xfedcba987654ffff',f'mov rcx,{n:#x}',f'mov rdx,{d:#x}',
                      'push qword 0x8d7','popfq',f'case_{index}: pdep rax,rcx,rdx',f'after_{index}: nop']
            continue
        if op in ('popcnt','bsf'):
            register={16:'ax',32:'eax',64:'rax'}[d];operand={16:'word',32:'dword',64:'qword'}[d]
            lines += ['mov rax,0xfedcba987654ffff',f'mov rcx,{n:#x}','mov [abs 0x60000],rcx',
                      'push qword 0x8d7','popfq',f'case_{index}: {op} {register}, '+
                      (f'{operand} [abs 0x60000]' if memory else {16:'cx',32:'ecx',64:'rcx'}[d]),
                      f'after_{index}: nop']
            continue
        ax=0xfedcba9876540000|(n&0xffff);dx=0x123456789abc0000|((n>>16)&0xffff)
        cx=0x1122334455660000|(d&0xffff)
        lines += [f'mov rax,{ax:#x}',f'mov rdx,{dx:#x}',f'mov rcx,{cx:#x}',
                  'mov r14,0x5ffb8','mov [abs 0x60000],cx','push qword 0x8d7','popfq',
                  f'case_{index}: {op} '+('word [r14+0x48]' if memory else 'cx'),f'after_{index}: nop']
    lines += ['done: hlt','jmp done','cases_table:']
    lines += [f'dq case_{index},after_{index}' for index in range(len(cases))]
    source=output/'kernel.asm';source.write_text('\n'.join(lines)+'\n');commands=[]
    for asm,name in ((ROOT/'guest/smp/ap-start.asm','ap-start'),(source,'kernel'),(ROOT/'guest/boot/loader.asm','loader')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin',
              '-I',str(output)+'/', '-I',str(ROOT/'guest/smp')+'/',str(asm),'-o',str(output/(name+'.bin'))]
        subprocess.run(argv,check=True,capture_output=True,timeout=15);commands.append(argv)
        if name=='kernel':constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();offset=raw.index(b'DIV16P01')+8
    table,count,done=struct.unpack_from('<3Q',raw,offset)
    rows=[dict(zip(('pc','next_pc'),struct.unpack_from('<2Q',raw,table-m['kernel_va']+index*16)),
               op=op,memory=memory,**(dict(source=n,bits=d) if op in ('popcnt','bsf') else
                 dict(source=n,mask=d,bits=64) if op=='pdep' else dict(dividend=n,divisor=d)))
          for index,(op,memory,n,d) in enumerate(cases)]
    assert count==len(rows)
    write_json(output/'build.json',dict(commands=commands,cases=rows,done=done,
        source_sha256={str(p):sha256(p) for p in (source,ROOT/'guest/boot/loader.asm',ROOT/'guest/smp/ap-start.asm',Path(__file__))}))
    return raw,m['kernel_va'],rows,done


def main():
    p=argparse.ArgumentParser();p.add_argument('--output',required=True,type=Path)
    p.add_argument('--qemu',type=Path,default=ROOT/'build/globe-sony-msr/qemu-system-x86_64-sony-xstate-aux.exe')
    args=p.parse_args();out=args.output.resolve();out.mkdir(parents=True,exist_ok=False)
    build_dir=ROOT/'build/native-div16'/out.name;raw,base,cases,done=build(build_dir);checked=[]
    with Probe(args.qemu,build_dir,'authored-native-div16',cpu='EPYC') as probe:
        for case in cases:
            pc=case['pc'];before=probe.stop_at(pc);insn=next(decoder().disasm(probe.remote.memory(pc,15),pc,count=1))
            assert insn.mnemonic==case['op'] and insn.operands[0].size==case.get('bits',16)//8
            assert bytes(insn.bytes)==raw[pc-base:pc-base+insn.size]
            expected=predict(insn,before,probe.remote.memory)
            reads={(r['address'],len(bytes.fromhex(r['bytes_hex']))):bytes.fromhex(r['bytes_hex']) for r in expected['reads']}
            signal=probe.remote.command('s');after=probe.remote.architectural_registers()
            assert signal.startswith(('T05','S05')) and after['rip']==case['next_pc']
            verify(insn,before,after,lambda at,n:reads[(at,n)],[])
            checked.append(dict(**case,bytes_hex=insn.bytes.hex(),before=before,after=after,
                                reads=expected['reads'],flags_mask=expected['flags_mask']))
        probe.stop_at(done);write_json(probe.run/'div16-cases.json',checked)
        probe.session.qmp('quit');probe.session.proc.wait(timeout=5);assert probe.session.proc.returncode==0
        run=probe.run
    for source in (build_dir/'kernel.asm',build_dir/'build.json',run/'gdb-transcript.json',run/'qmp.json',run/'launch.json',run/'div16-cases.json'):
        shutil.copyfile(source,out/source.name)
    result=dict(passed=True,raw_run=str(run),qemu_sha256=sha256(args.qemu),
                authored_div16_steps=sum(c['op'] in ('div','idiv') for c in checked),
                authored_popcnt_steps=sum(c['op']=='popcnt' for c in checked),
                authored_pdep_steps=sum(c['op']=='pdep' for c in checked),
                authored_bsf_steps=sum(c['op']=='bsf' for c in checked),
                sony_kernel_loaded=False,sony_instruction_credit=0,hle_interventions=0)
    write_json(out/'result.json',result);print(json.dumps(result))


if __name__=='__main__':main()
