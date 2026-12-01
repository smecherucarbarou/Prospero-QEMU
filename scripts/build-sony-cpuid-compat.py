"""Incrementally link a separate CPU personality executable; preserve both originals."""
import json,os,re,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    b=ROOT/'build/globe-sony-msr';out=ROOT/'build/sony-cpuid-compat';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/sony-cpuid-continuation';evidence.mkdir(exist_ok=True)
    stock=b/'qemu-system-x86_64.exe';titania=b/'qemu-system-x86_64-titania-lbr.exe'
    preserved={str(p):sha256(p) for p in (stock,titania)}
    source=ROOT/'third_party/qemu/target/i386/cpu.c';text=source.read_text()
    marker='void cpu_x86_cpuid(CPUX86State *env, uint32_t index, uint32_t count,'
    assert text.count(marker)==1
    text=text.replace(marker,'#include "ps5-cpuid-personality.inc"\n\n'+marker)
    start=text.index(marker);end=text.index('\n}\n',start)
    text=text[:end]+'\n    ps5_cpuid_leave(cpu, original_index, eax);'+text[end:]
    anchor='    threads_per_pkg = x86_threads_per_pkg(topo_info);'
    assert text.count(anchor)==1
    text=text.replace(anchor,'    uint32_t original_index = index;\n\n    if (ps5_cpuid_enter(cpu, index, eax, ebx, ecx, edx)) {\n        return;\n    }\n\n'+anchor)
    anchor='static void x86_cpu_reset_hold(Object *obj, ResetType type)'
    start=text.index(anchor);end=text.index('\n}\n',start)
    text=text[:end]+'\n    ps5_cpuid_reset(obj);'+text[end:]
    anchor='    device_class_set_props(dc, x86_cpu_properties);';assert text.count(anchor)==1
    text=text.replace(anchor,anchor+'\n    ps5_cpuid_properties(oc);')
    anchor='    .instance_init = x86_cpu_initfn,';assert text.count(anchor)==1
    text=text.replace(anchor,anchor+'\n    .instance_finalize = ps5_cpuid_finalize,')
    cpu=out/'cpu.c';cpu.write_text(text)
    inc=ROOT/'qemu-overlay/target/i386/ps5-cpuid-personality.inc';(out/inc.name).write_bytes(inc.read_bytes())
    ninja=(b/'build-titania-lbr.ninja').read_text()
    ninja=ninja.replace('libqemu-x86_64-softmmu.a.p/target_i386_cpu.c.obj','libqemu-x86_64-softmmu.a.p/target_i386_cpu-sony-cpuid.c.obj')
    escape=lambda p:p.resolve().as_posix().replace(':','$:').replace(' ','$ ')
    ninja=ninja.replace('../../third_party/qemu/target/i386/cpu.c',escape(cpu))
    ninja=re.sub(r'libqemu-x86_64-softmmu\.a(?!\.p)','libqemu-x86_64-softmmu-sony-cpuid.a',ninja)
    target='qemu-system-x86_64-sony-cpuid.exe';ninja=ninja.replace(titania.name,target)
    path=b/'build-sony-cpuid.ninja';path.write_text(ninja)
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(b),'-f',path.name,'-j','2',target],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    assert all(sha256(p)==h for p,h in preserved.items())
    write_json(evidence/'build.json',dict(preserved=preserved,qemu_sha256=sha256(b/target),binary=str(b/target),
        cpu_source_sha256=sha256(cpu),base_cpu_sha256=sha256(source),policy_source_sha256=sha256(inc),
        default_off=True,policy='measured-qemu-identity-v1',authentic_sony_masks=False,build_log=str(out/'build.log')))
    print(str(b/target))


if __name__=='__main__':main()
