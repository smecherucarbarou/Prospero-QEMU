"""Read-only XCR0 diagnostic in another separate incremental CPU build."""
import json,os,re,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    b=ROOT/'build/globe-sony-msr';out=ROOT/'build/sony-xstate-readback';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/native-xstate-continuation';evidence.mkdir(exist_ok=True)
    prior=json.loads((ROOT/'evidence/native-mp4-continuation/build.json').read_text())
    preserved={**prior['preserved'],prior['binary']:prior['qemu_sha256']}
    xcr_only=b/'qemu-system-x86_64-sony-xstate.exe'
    if xcr_only.exists():preserved[str(xcr_only)]=sha256(xcr_only)
    fpu_only=b/'qemu-system-x86_64-sony-xstate-fpu.exe'
    if fpu_only.exists():preserved[str(fpu_only)]=sha256(fpu_only)
    assert all(sha256(p)==h for p,h in preserved.items())
    source=ROOT/'build/sony-cpuid-compat/cpu.c';text=source.read_text()
    cpuid_inc=ROOT/'build/sony-cpuid-compat/ps5-cpuid-personality.inc'
    (out/cpuid_inc.name).write_bytes(cpuid_inc.read_bytes())
    inc=ROOT/'qemu-overlay/target/i386/ps5-xcr0-readback.inc';(out/inc.name).write_bytes(inc.read_bytes())
    anchor='#include "ps5-cpuid-personality.inc"';assert text.count(anchor)==1
    text=text.replace(anchor,anchor+'\n#include "ps5-xcr0-readback.inc"')
    anchor='    ps5_cpuid_properties(oc);';assert text.count(anchor)==1
    text=text.replace(anchor,anchor+'\n    ps5_xcr0_property(oc);\n    ps5_fpu_control_property(oc);\n    ps5_tsc_aux_property(oc);')
    cpu=out/'cpu.c';cpu.write_text(text)
    ninja=(b/'build-sony-mp4.ninja').read_text()
    ninja=ninja.replace('libqemu-x86_64-softmmu.a.p/target_i386_cpu-sony-cpuid.c.obj','libqemu-x86_64-softmmu.a.p/target_i386_cpu-sony-xstate.c.obj')
    escape=lambda p:p.resolve().as_posix().replace(':','$:').replace(' ','$ ')
    ninja=ninja.replace(escape(source),escape(cpu))
    ninja=re.sub(r'libqemu-x86_64-softmmu-sony-mp4\.a(?!\.p)','libqemu-x86_64-softmmu-sony-xstate.a',ninja)
    target='qemu-system-x86_64-sony-xstate-aux.exe';ninja=ninja.replace('qemu-system-x86_64-sony-mp4.exe',target)
    path=b/'build-sony-xstate.ninja';path.write_text(ninja)
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(b),'-f',path.name,'-j','2',target],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    assert all(sha256(p)==h for p,h in preserved.items())
    write_json(evidence/'build.json',dict(preserved=preserved,binary=str(b/target),qemu_sha256=sha256(b/target),
        cpu_source_sha256=sha256(cpu),diagnostic_source_sha256=sha256(inc),cpu_behavior_changed=False,build_log=str(out/'build.log')))
    print(str(b/target))


if __name__=='__main__':main()
