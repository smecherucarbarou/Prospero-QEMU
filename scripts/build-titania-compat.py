"""Build a separate Titania QEMU using existing reviewed objects; preserve stock."""
import hashlib,json,os,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    b=ROOT/'build/globe-sony-msr';out=ROOT/'build/titania-uart-compat';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/titania-uart-continuation';evidence.mkdir(exist_ok=True)
    stock=sha256(b/'qemu-system-x86_64.exe')
    expected=json.loads((ROOT/'evidence/globe700-sony-msr/runtime-suite.json').read_text())['qemu_sha256']
    if stock!=expected:raise ValueError('Stock QEMU differs from the validated CPU build')
    original=ROOT/'third_party/qemu/target/i386/cpu-dump.c';text=original.read_text()
    anchor='        qemu_fprintf(f, "PS5LAB_ARCH_MSR_174='
    if text.count(anchor)!=1:raise ValueError('Unknown CPU diagnostic source')
    fields=((0x1d9,'ps5lab_debugctl'),(0x1db,'ps5lab_lastbranch_from'),(0x1dc,'ps5lab_lastbranch_to'),(0x1dd,'ps5lab_lastint_from'),(0x1de,'ps5lab_lastint_to'))
    extra=''.join('        qemu_fprintf(f, "PS5LAB_ARCH_MSR_%x=%%016" PRIx64 "\\n", env->%s);\n'%(msr,field) for msr,field in fields)
    text=text.replace(anchor,extra+anchor)
    cpu=out/'cpu-dump.c';cpu.write_text(text)
    ninja=(b/'build.ninja').read_text()
    ninja=ninja.replace('libsystem.a.p/hw_char_ps5-titania-uart.c.obj','libsystem.a.p/hw_char_ps5-titania-uart-compat.c.obj')
    ninja=ninja.replace('libqemu-x86_64-softmmu.a.p/target_i386_cpu-dump.c.obj','libqemu-x86_64-softmmu.a.p/target_i386_cpu-dump-titania-lbr.c.obj')
    escape=lambda p:p.resolve().as_posix().replace(':','$:').replace(' ','$ ')
    device=ROOT/'qemu-overlay/hw/char/ps5-titania-uart.c'
    ninja=ninja.replace('../../third_party/qemu/hw/char/ps5-titania-uart.c',escape(device))
    ninja=ninja.replace('../../third_party/qemu/target/i386/cpu-dump.c',escape(cpu))
    target='qemu-system-x86_64-titania-lbr.exe'
    ninja=ninja.replace('qemu-system-x86_64.exe',target)
    path=b/'build-titania-lbr.ninja';path.write_text(ninja)
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(b),'-f',path.name,'-j','2',target],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    assert sha256(b/'qemu-system-x86_64.exe')==stock
    receipt=evidence/'build.json'
    if receipt.exists():
        prior=json.loads(receipt.read_text());write_json(evidence/('build-'+prior['qemu_sha256'][:12]+'.json'),prior)
    write_json(receipt,dict(stock_sha256=stock,qemu_sha256=sha256(b/target),binary=str(b/target),device_source_sha256=sha256(device),cpu_diagnostic_source_sha256=sha256(cpu),stock_cpu_source_sha256=sha256(original),cpu_behavior_changed=False,default_off=True,build_log=str(out/'build.log')))
    print(str(receipt))

if __name__=='__main__':main()
