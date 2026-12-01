"""Own CPU experiments only; synthetic shadow state has no hardware claims."""
import json
from pathlib import Path
import struct
import subprocess
import time

from .boot import validate_profile
from .harness import ROOT,sha256,tool,write_json
from .lbr_probe import CPU,Probe,migration

PROPERTY='x-ps5lab-sony-msr-experiment'
EXPERIMENT_CPU=CPU+','+PROPERTY+'=on'
QEMU=ROOT/'build/globe-sony-msr/qemu-system-x86_64.exe'
OUT=ROOT/'evidence/globe700-sony-msr'
BSP=[1,*[0xfedcba9800000100+i for i in range(8)]]
AP=[1,*[0x0123456700000200+i for i in range(8)]]


def build(lbr=True):
    output=ROOT/('build/sony-msr-probe-'+str(int(lbr)));output.mkdir(parents=True,exist_ok=True)
    m=validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))['memory']
    constants={k.upper():int(v) for k,v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base']>>39)&511,DMAP_PDPT=(m['dmap_base']>>30)&511,KERNEL_BYTES=0,LBR_ENABLED=int(lbr))
    commands=[]
    for source,role in (('guest/smp/ap-start.asm','ap-start'),('guest/boot/sony-msr-probe.asm','kernel'),('guest/boot/loader.asm','loader')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k,v in constants.items()))
        argv=[tool('nasm',[]),'-Werror','-f','bin','-I',str(output)+'/',
              '-I',str(ROOT/'guest/smp')+'/',str(ROOT/source),'-o',str(output/(role+'.bin'))]
        subprocess.run(argv,check=True,capture_output=True,timeout=20);commands.append(argv)
        if role=='kernel':constants['KERNEL_BYTES']=(output/'kernel.bin').stat().st_size
    raw=(output/'kernel.bin').read_bytes();at=m['kernel_entry']-m['kernel_va']
    assert struct.unpack_from('<Q',raw,at+8)[0]==0x31524d53594e4f53
    labels=dict(zip(('checkpoint','restored','reset_ready'),struct.unpack_from('<3Q',raw,at+16)))
    write_json(output/'build.json',dict(commands=commands,labels=labels,source_hashes={
        source:sha256(ROOT/source) for source in ('guest/boot/sony-msr-probe.asm','guest/smp/ap-start.asm','guest/boot/loader.asm')}))
    return output,labels


def snapshots(raw):return {hex(at):list(struct.unpack_from('<9Q',raw,at)) for at in (0x100,0x180,0x200,0x280,0x300,0x380,0x400,0x480)}


def check(raw):
    rows=snapshots(raw)
    checks=dict(zero_reset=rows['0x100']==[0]*9,bsp_roundtrip=rows['0x180']==BSP,
        rejected_and_cpl_writes_preserve_state=rows['0x200']==BSP,ap_independent_reset=rows['0x280']==[0]*9,
        ap_roundtrip=rows['0x300']==AP,bsp_isolated_from_ap=rows['0x380']==BSP,
        gp_count=struct.unpack_from('<I',raw,12)[0]==19,
        cpl3_faults=struct.unpack_from('<I',raw,0x28)[0]==3,
        nested_gp_return=struct.unpack_from('<I',raw,0x2c)[0]==1)
    return dict(passed=all(checks.values()),checks=checks,snapshots=rows)


def run(lbr=True):
    output,labels=build(lbr)
    cpu=EXPERIMENT_CPU.replace('amd-lbr=on','amd-lbr='+('on' if lbr else 'off'))
    report=dict(passed=False,qemu_sha256=sha256(QEMU),cpu=cpu,sony_bytes_loaded=False)
    with Probe(QEMU,output,'sony-msr-own',cpu=cpu) as source:
        report['source_run']=str(source.run)
        try:
            report['checkpoint_registers']=source.stop_at(labels['checkpoint'])
            raw=source.read();(source.run/'mailbox.bin').write_bytes(raw)
            report['own_checks']=check(raw);assert report['own_checks']['passed'],report['own_checks']
            source.session.qmp('cont');source.session.qmp('stop')
            with Probe(QEMU,output,'sony-msr-migrate',cpu=cpu,incoming=True) as dest:
                report['destination_run']=str(dest.run)
                report['migration']=migration(source,dest);assert report['migration']['status']=='completed'
                dest.session.qtest('writel 0x60014 1')
                report['restored_registers']=dest.stop_at(labels['restored'])
                restored=dest.read();(dest.run/'mailbox.bin').write_bytes(restored)
                rows=snapshots(restored)
                report['both_vcpu_migration_preserved']=rows['0x400']==BSP and rows['0x480']==AP
                assert report['both_vcpu_migration_preserved']
                dest.remote.command(f'Z1,{labels["reset_ready"]:x},1')
                dest.session.qmp('system_reset')
                deadline=time.monotonic()+3
                while time.monotonic()<deadline:
                    if dest.remote.architectural_registers()['rip']==0xfff0:break
                    time.sleep(.01)
                signal=dest.remote.command('c');state=dest.remote.architectural_registers()
                assert state['rip']==labels['reset_ready'],(signal,state)
                reset=dest.read();(dest.run/'reset-mailbox.bin').write_bytes(reset)
                report['system_reset_zero']=snapshots(reset)['0x100']==[0]*9
                report['passed']=report['system_reset_zero']
        except Exception as e:report['error']=f'{type(e).__name__}: {e}'
        write_json(source.run/'report.json',report)
    return report


def migration_mismatches():
    output,_=build();rows=[]
    for before,after in ((True,False),(False,True)):
        cpu=lambda on:CPU+','+PROPERTY+'='+('on' if on else 'off')
        with Probe(QEMU,output,'sony-msr-mismatch-src',cpu=cpu(before)) as source:
            with Probe(QEMU,output,'sony-msr-mismatch-dst',cpu=cpu(after),incoming=True) as dest:
                outcome=migration(source,dest);dest.session.close()
                message=('Incompatible synthetic Sony MSR migration state' if before else 'Missing synthetic Sony MSR migration state')
                stderr=(dest.run/'stderr.log').read_text(errors='replace')
                rows.append(dict(source_enabled=before,destination_enabled=after,outcome=outcome,
                    source_run=str(source.run),destination_run=str(dest.run),expected=message,
                    passed=outcome['status']=='failed' and message in stderr))
    return dict(passed=all(r['passed'] for r in rows),cases=rows)
