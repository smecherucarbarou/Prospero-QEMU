"""Add read-only native TSC receipts to a separate, incrementally linked QEMU."""
import json,os,re,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    b=ROOT/'build/globe-sony-msr';out=ROOT/'build/sony-tsc-receipt';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/native-tsc-continuation';evidence.mkdir(exist_ok=True)
    prior=json.loads((ROOT/'evidence/sony-cpuid-continuation/build.json').read_text())
    preserved={**prior['preserved'],prior['binary']:prior['qemu_sha256']}
    assert all(sha256(p)==h for p,h in preserved.items())
    source=ROOT/'third_party/qemu/target/i386/tcg/misc_helper.c';text=source.read_text()
    anchor='    val = cpu_get_tsc(env) + env->tsc_offset + env->ps5lab_tsc_offset;'
    assert text.count(anchor)==1
    receipt=(ROOT/'qemu-overlay/target/i386/ps5-native-tsc-receipt.inc').read_text()
    text=text.replace(anchor,anchor+'\n'+receipt)
    text=text.replace('#include "helper-tcg.h"','#include "tcg/helper-tcg.h"')
    helper=out/'misc_helper.c';helper.write_text(text)
    ninja=(b/'build-sony-cpuid.ninja').read_text()
    ninja=ninja.replace('libqemu-x86_64-softmmu.a.p/target_i386_tcg_misc_helper.c.obj',
                        'libqemu-x86_64-softmmu.a.p/target_i386_tcg_misc_helper-tsc.c.obj')
    escape=lambda p:p.resolve().as_posix().replace(':','$:').replace(' ','$ ')
    ninja=ninja.replace('../../third_party/qemu/target/i386/tcg/misc_helper.c',escape(helper))
    ninja=re.sub(r'libqemu-x86_64-softmmu-sony-cpuid\.a(?!\.p)','libqemu-x86_64-softmmu-sony-tsc.a',ninja)
    target='qemu-system-x86_64-sony-tsc.exe';ninja=ninja.replace('qemu-system-x86_64-sony-cpuid.exe',target)
    path=b/'build-sony-tsc.ninja';path.write_text(ninja)
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(b),'-f',path.name,'-j','2',target],env=env,
                       stdout=log,stderr=subprocess.STDOUT,check=True)
    assert all(sha256(p)==h for p,h in preserved.items())
    write_json(evidence/'build.json',dict(preserved=preserved,qemu_sha256=sha256(b/target),binary=str(b/target),
        helper_source_sha256=sha256(helper),base_helper_sha256=sha256(source),cpu_behavior_changed=False,
        receipt_source_sha256=sha256(ROOT/'qemu-overlay/target/i386/ps5-native-tsc-receipt.inc'),build_log=str(out/'build.log')))
    print(str(b/target))


if __name__=='__main__':main()
