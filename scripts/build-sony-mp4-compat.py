"""Add the bounded MP4 configuration device using existing QEMU objects/rules."""
import json,os,re,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    b=ROOT/'build/globe-sony-msr';out=ROOT/'build/sony-mp4-compat';out.mkdir(exist_ok=True)
    evidence=ROOT/'evidence/native-mp4-continuation';evidence.mkdir(exist_ok=True)
    prior=json.loads((ROOT/'evidence/native-tsc-continuation/build.json').read_text())
    preserved={**prior['preserved'],prior['binary']:prior['qemu_sha256']}
    assert all(sha256(p)==h for p,h in preserved.items())
    ninja=(b/'build-sony-tsc.ninja').read_text();old='libsystem.a.p/hw_char_ps5-titania-uart-compat.c.obj'
    new='libsystem.a.p/hw_misc_ps5-mp4-assist.c.obj';start=ninja.index('build '+old+':');end=ninja.index('\n\n',start)
    edge=ninja[start:end].replace(old,new)
    escape=lambda p:p.resolve().as_posix().replace(':','$:').replace(' ','$ ')
    source=ROOT/'qemu-overlay/hw/misc/ps5-mp4-assist.c'
    edge=edge.replace(escape(ROOT/'qemu-overlay/hw/char/ps5-titania-uart.c'),escape(source))
    lines=ninja.splitlines()
    for n,line in enumerate(lines):
        if line.startswith('build ') and old in line and ('STATIC_LINKER' in line or 'c_LINKER' in line):
            lines[n]=line.replace(old,old+' '+new)
    ninja='\n'.join(lines)+'\n\n'+edge+'\n\n'
    ninja=re.sub(r'libsystem\.a(?!\.p)','libsystem-sony-mp4.a',ninja)
    ninja=re.sub(r'libqemu-x86_64-softmmu-sony-tsc\.a(?!\.p)','libqemu-x86_64-softmmu-sony-mp4.a',ninja)
    target='qemu-system-x86_64-sony-mp4.exe';ninja=ninja.replace('qemu-system-x86_64-sony-tsc.exe',target)
    path=b/'build-sony-mp4.ninja';path.write_text(ninja)
    env=os.environ.copy();env['PATH']=(os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin;'+os.environ.get('MSYS2_ROOT','C:/msys64')+'/usr/bin;')+env.get('PATH','')
    with (out/'build.log').open('wb') as log:
        subprocess.run([(__import__('shutil').which('ninja') or os.environ.get('MSYS2_ROOT','C:/msys64')+'/ucrt64/bin/ninja.exe'),'-C',str(b),'-f',path.name,'-j','2',target],env=env,
                       stdout=log,stderr=subprocess.STDOUT,check=True)
    assert all(sha256(p)==h for p,h in preserved.items())
    write_json(evidence/'build.json',dict(preserved=preserved,binary=str(b/target),qemu_sha256=sha256(b/target),
        device_source_sha256=sha256(source),default_off=True,semantics='four written-word latches only; no commands/completion/DMA',build_log=str(out/'build.log')))
    print(str(b/target))


if __name__=='__main__':main()
