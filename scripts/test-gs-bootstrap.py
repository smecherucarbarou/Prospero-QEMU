"""Identical original architectural guest on custom and pristine upstream QEMU."""
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,QemuSession,new_run,sha256,tool,write_json


def main():
    output=ROOT/'build/phase12';output.mkdir(parents=True,exist_ok=True)
    guest=output/'gs-bootstrap.bin'
    subprocess.run([tool('nasm',[]),'-Werror','-f','bin',
        str(ROOT/'guest/boot/gs-bootstrap-probe.asm'),'-o',str(guest)],check=True)
    cases=[]
    for variant in ('qemu-display','qemu-upstream'):
        run=new_run('gs-bootstrap-'+variant)
        args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single','-cpu','EPYC',
            '-m','64','-smp','1','-kernel',str(guest),'-display','none','-nic','none',
            '-serial','none','-monitor','none','-chardev','file,id=dbg,path=debugcon.log',
            '-device','isa-debugcon,iobase=0x402,chardev=dbg','-no-reboot','-no-shutdown',
            '-d','int,guest_errors','-D','qemu-trace.log','-S']
        with QemuSession(str(ROOT/'build'/variant/'qemu-system-x86_64.exe'),run,args) as s:
            s.qmp('cont');deadline=time.monotonic()+15
            while True:
                debug=(run/'debugcon.log').read_text(errors='replace')
                if 'GS12:PASS' in debug or 'GS12:FAIL' in debug:break
                if time.monotonic()>deadline:raise TimeoutError(str(run))
                time.sleep(.01)
            s.qmp('stop')
            s.qmp('human-monitor-command',{'command-line':'pmemsave 0x74000 80 mailbox.bin'})
            s.qmp('human-monitor-command',{'command-line':'pmemsave 0 8 zero.bin'})
            registers=s.qmp('human-monitor-command',{'command-line':'info registers'})
            s.qmp('quit');s.proc.wait(timeout=5)
        data=(run/'mailbox.bin').read_bytes()
        u64=lambda n:struct.unpack_from('<Q',data,n)[0]
        u32=lambda n:struct.unpack_from('<I',data,n)[0]
        trace=(run/'qemu-trace.log').read_text()
        faults=[(int(v,16),int(e,16)) for v,e in re.findall(r'v=([0-9a-f]+) e=([0-9a-f]+)',trace)]
        checks=dict(signature=data[:8]==b'P5GS2001',guest_pass=u32(8)==1 and 'GS12:PASS' in debug,
            two_expected_exceptions=u32(12)==2 and faults==[(13,0),(14,0)],
            gs_zero_reads_physical_zero=u64(16)==int.from_bytes((run/'zero.bin').read_bytes(),'little'),
            last_fault_is_pf=u32(24)==14 and u64(32)==0 and u64(40)==0xffff900000000000,
            selector_unchanged=struct.unpack_from('<H',data,48)[0]==16,
            swapgs_exchanges_bases=u64(56)==0xffff800000122000 and u64(64)==0xffff800000120000,
            aliased_memory_effects=u32(72)==u32(76)==1,no_triple_fault='Triple fault' not in trace)
        case=dict(run_dir=str(run),passed=all(checks.values()),checks=checks,registers=registers,
            guest_sha256=sha256(guest),source_sha256=sha256(ROOT/'guest/boot/gs-bootstrap-probe.asm'))
        write_json(run/'report.json',case);cases.append(case)
    result=dict(passed=all(c['passed'] for c in cases),cases=cases,
        identical_guest=cases[0]['guest_sha256']==cases[1]['guest_sha256'],
        scope='Synthetic memory and controlled exception recovery only; no Sony state inferred')
    write_json(output/'synthetic-suite.json',result)
    print(json.dumps(result,indent=2))
    return 0 if result['passed'] and result['identical_guest'] else 1


if __name__=='__main__':sys.exit(main())
