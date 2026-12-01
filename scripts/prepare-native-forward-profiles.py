"""Measure the private QEMU binary with existing bounded RAM/CPUID probes."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.artifacts import copy_stream

if __name__=='__main__':
    build=json.loads((ROOT/'evidence/native-forward/build.json').read_text())
    binary=Path(build['binary']);assert sha256(binary)==build['qemu_sha256']
    old=json.loads(Path(__import__('os').environ.get('PS5LAB_CAPTURES_DIR', str(Path(__file__).resolve().parents[1] / 'captures')), 'run16-restart-20261122-172539/recovered-stage/launch.json').read_text())['argv']
    cpu=old[old.index('-cpu')+1]
    output=Path(build['profile_directory']);output.mkdir(exist_ok=True)
    for script,extra,name in [('capture-globe-ram-layout.py',['--ram-mib','16384'],'ram'),
                             ('capture-globe-cpuid.py',[],'cpuid'),
                             ('capture-globe-cpuid.py',['--with-hypervisor'],'cpuid-hypervisor')]:
        report=output/(name+('-report.json' if name=='ram' else '-profile.json'))
        if report.exists():
            assert json.loads(report.read_text())['qemu_sha256']==build['qemu_sha256']
            continue
        target=output
        if (output/(name+'-probe-claimed.json')).exists():
            target=output/(name+'-retry');target.mkdir(exist_ok=True)
            if name=='cpuid-hypervisor':copy_stream(output/'cpuid-profile.json',target/'cpuid-profile.json')
        with (output/(name+'-capture.log')).open('wb') as log:
            subprocess.run([sys.executable,str(ROOT/'scripts'/script),'--qemu',str(binary),'--cpu',cpu,
                            '--output',str(target),*extra],cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=45)
        if target!=output:
            for path in target.glob(name+'-*'):
                if path.is_file() and not (output/path.name).exists():copy_stream(path,output/path.name)
    previous=json.loads((ROOT/'runs/native-xstate-aux-profiles/ram-report.json').read_text())
    current=json.loads((output/'ram-report.json').read_text())
    assert current['e820']==previous['e820'] and current['memory_size_summary']==previous['memory_size_summary']
    previous_cpu=json.loads((ROOT/'runs/native-xstate-aux-profiles/cpuid-hypervisor-profile.json').read_text())
    current_cpu=json.loads((output/'cpuid-hypervisor-profile.json').read_text())
    assert current_cpu['rows']==previous_cpu['rows']
    write_json(ROOT/'evidence/native-forward/profile-equivalence.json',dict(passed=True,qemu_sha256=sha256(binary),
        same_e820=True,same_ram=True,same_cpuid_rows=True,sony_instructions_executed=0))
    print(str(output),flush=True)
