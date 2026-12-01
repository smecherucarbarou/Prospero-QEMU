"""Build authored x86 arithmetic, compare runtime results to unbounded math."""
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json,tool
from ps5lab.efi_vm import NATIVE_RAM_TYPES


def main():
    build=ROOT/'build/globe-efi-vm';build.mkdir(parents=True,exist_ok=True)
    out=ROOT/'evidence/globe700-efi-vm';out.mkdir(parents=True,exist_ok=True)
    asm=ROOT/'guest/boot/efi-vm-math.asm';c=ROOT/'guest/boot/efi-vm-math.c'
    obj=build/'efi-vm-math.o';exe=build/'efi-vm-math.exe'
    nasm=tool('nasm',[])
    gcc=tool('gcc',[])
    commands=[[nasm,'-Werror','-f','win64',str(asm),'-o',str(obj)],
              [gcc,'-Wall','-Wextra','-Werror','-O2',str(c),str(obj),'-o',str(exe)]]
    for argv in commands:subprocess.run(argv,check=True,capture_output=True,text=True,timeout=30)
    execution=subprocess.run([str(exe)],check=True,capture_output=True,text=True,timeout=10)
    records=[];mask=(1<<64)-1
    for line in execution.stdout.splitlines():
        values=[int(v,16) for v in line.split(',')]
        assert len(values)==12
        base,end,pages,kind=values[:4]
        expected=[((base+0x3fff)&mask)&~0x3fff,end&~0x3fff,(pages<<12)&mask,
                  (base+((pages<<12)&mask))&mask,int(base+((pages<<12)&mask)>mask),
                  int(kind in NATIVE_RAM_TYPES),int(base+0x3fff>mask),pages>>52]
        assert values[4:]==expected,(values,expected)
        records.append(dict(input=values[:4],actual=values[4:],independent_expected=expected,passed=True))
    assert len(records)==15
    disasm=subprocess.run([tool('objdump',[]),'-d','-M','intel',str(obj)],
                          check=True,capture_output=True,text=True,timeout=30)
    (out/'authored-arithmetic-objdump.txt').write_text(disasm.stdout)
    (out/'authored-arithmetic-stdout.txt').write_text(execution.stdout)
    write_json(out/'authored-arithmetic.json',dict(passed=True,records=records,commands=commands,
        executable_sha256=sha256(exe),sources={str(p.relative_to(ROOT)):sha256(p) for p in (asm,c)},
        tool_hashes={p:sha256(p) for p in (nasm,gcc)},host_x86_64_execution=True,
        sony_code_executed=False,qemu_execution=False,sony_instructions_added=0))
    print(json.dumps(dict(authored_x86_arithmetic_vectors=len(records),passed=True,sony_execution=False)))


if __name__=='__main__':main()
