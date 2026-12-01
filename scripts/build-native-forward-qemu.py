"""Incrementally build private MP4 migration objects; preserve all prior outputs."""
import json
import os
import re
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    base=ROOT/'build/globe-sony-msr';out=ROOT/'build/native-forward-qemu-v3';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/native-forward';evidence.mkdir(exist_ok=True)
    prior=json.loads((ROOT/'evidence/native-xstate-continuation/build.json').read_text())
    preserved={**prior['preserved'],prior['binary']:prior['qemu_sha256']}
    previous=ROOT/'build/native-forward-qemu/qemu-system-x86_64-native-forward.exe'
    if previous.exists():preserved[str(previous)]=sha256(previous)
    second=ROOT/'build/native-forward-qemu-v2/qemu-system-x86_64-native-forward.exe'
    if second.exists():preserved[str(second)]=sha256(second)
    if not all(sha256(p)==h for p,h in preserved.items()):raise ValueError('Previous QEMU binary changed')
    text=(base/'build-sony-xstate.ninja').read_text()
    def block(prefix):
        a=text.index(prefix);b=text.index('\n\n',a);return text[a:b]
    escape=lambda path:Path(path).resolve().as_posix().replace(':','$:').replace(' ','$ ')
    old_obj='libsystem.a.p/hw_misc_ps5-mp4-assist.c.obj'
    old_uart='libsystem.a.p/hw_char_ps5-titania-uart-compat.c.obj'
    old_cpu='libqemu-x86_64-softmmu.a.p/target_i386_cpu-sony-xstate.c.obj'
    old_cpu_archive='libqemu-x86_64-softmmu-sony-xstate.a'
    cpu=out/'cpu.c';cpu.write_bytes((ROOT/'build/sony-xstate-readback/cpu.c').read_bytes())
    for name,source in [('ps5-cpuid-personality.inc',ROOT/'qemu-overlay/target/i386/ps5-cpuid-personality.inc'),
                        ('ps5-xcr0-readback.inc',ROOT/'qemu-overlay/target/i386/ps5-xcr0-readback.inc')]:
        (out/name).write_bytes(source.read_bytes())
    old_archive='libsystem-sony-mp4.a'
    old_binary='qemu-system-x86_64-sony-xstate-aux.exe'
    new_obj=escape(out/'mp4-migration.obj');new_archive=escape(out/'libsystem-forward.a')
    binary=out/'qemu-system-x86_64-native-forward.exe';new_binary=escape(binary)
    rules='\n\n'.join(block('rule '+name+'\n') for name in ('c_COMPILER','STATIC_LINKER_RSP','c_LINKER_RSP'))
    edges='\n\n'.join(block('build '+name+':') for name in (old_obj,old_uart,old_cpu,old_archive,old_cpu_archive,old_binary))
    budget_edge=block('build '+old_obj+':').replace(old_obj,escape(out/'native-budget.obj'))
    budget_edge=budget_edge.replace(escape(ROOT/'qemu-overlay/hw/misc/ps5-mp4-assist.c'),
        escape(ROOT/'qemu-overlay/hw/misc/ps5-native-budget.c'))
    edges=edges.replace(old_obj+' ',old_obj+' '+escape(out/'native-budget.obj')+' ')
    for old,new in ((old_obj,new_obj),(old_uart,escape(out/'titania-migration.obj')),(old_archive,new_archive),
                    (old_cpu,escape(out/'cpu-migration.obj')),(old_cpu_archive,escape(out/'libcpu-forward.a')),
                    (escape(ROOT/'build/sony-xstate-readback/cpu.c'),escape(cpu))):
        edges=edges.replace(old,new)
    edges=re.sub(re.escape(old_binary)+r'(?!\.p)',lambda m:new_binary,edges)
    edges+='\n\n'+budget_edge
    # builddir redirects Ninja bookkeeping as well as every new output.
    ninja=out/'build.ninja';ninja.write_text('builddir = '+escape(out)+'\n\n'+rules+'\n\n'+edges+'\n')
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(base),'-f',str(ninja),'-j','2',binary.as_posix()],
            env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    if not all(sha256(p)==h for p,h in preserved.items()):raise ValueError('Build changed a preserved binary')
    write_json(evidence/'build.json',dict(binary=str(binary),qemu_sha256=sha256(binary),preserved=preserved,
        profile_directory=str(ROOT/'runs/native-forward-v3-profiles'),
        checkpoint_compatible_predecessors=[sha256(p) for p in (previous,second) if p.exists()],
        device_source_sha256=sha256(ROOT/'qemu-overlay/hw/misc/ps5-mp4-assist.c'),
        semantics='Only existing four MP4 latches and validity mask gain migration; no new hardware semantics',
        build_log=str(out/'build.log')))
    print(str(binary),flush=True)


if __name__=='__main__':main()
