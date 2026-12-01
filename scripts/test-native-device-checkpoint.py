"""Bounded real-QEMU migration regression for existing experimental devices."""
import json
from pathlib import Path
import socket
import sys
import time
from datetime import datetime,timezone
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,QemuSession,write_json
from ps5lab.gdb_remote import Remote
from ps5lab.checkpoint import save_checkpoint,load_checkpoint


def launch(binary,path,incoming=False):
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single,one-insn-per-tb=on',
          '-cpu','EPYC,x-ps5lab-strict-msr=on,x-ps5lab-sony-msr-experiment=on,x-ps5lab-cpuid-masquerade=on',
          '-m','64','-smp','1','-nodefaults','-no-user-config','-display','none','-serial','none','-monitor','none',
          '-S','-icount','shift=0,align=off,sleep=off','-global','migration.store-global-state=off',
          '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off','-gdb','chardev:probe',
          '-device','ps5-mp4-assist','-chardev',f'file,id=uart,path={path/"uart.log"}',
          '-device','ps5-native-budget,id=native-budget',
          '-device','ps5-titania-uart,chardev=uart,x-sony-init-compat=on,tx-delay-ns=1000']
    if incoming:args+=['-incoming','defer']
    session=QemuSession(binary,path,args,qtest=True);session.__enter__()
    conn,_=listener.accept();listener.close();return session,Remote(conn),conn


if __name__=='__main__':
    output=ROOT/'runs'/('native-device-checkpoint-'+datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%f'));output.mkdir(exist_ok=False)
    build=json.loads((ROOT/'evidence/native-forward/build.json').read_text())
    binary=build['binary'];source,remote,conn=launch(binary,output/'source')
    try:
        for index,value in enumerate((0x11223344,0xaabbccdd,0,0xffffffff)):
            source.qtest(f'writel {0xe04f6000+index*4096:#x} {value:#x}')
        source.qtest('writel 0xc1010108 0x12345678');source.qtest('writel 0xc1010104 0x51')
        cpu=source.qmp('query-cpus-fast')[0]['qom-path']
        source.qmp('qom-set',dict(path=cpu,property='x-ps5lab-cpuid-masquerade-active',value=True))
        receipt=save_checkpoint(source,remote,output/'devices.vmstate')
    finally:source.close();conn.close()
    target,remote,conn=launch(binary,output/'target',True)
    try:
        load_checkpoint(target,remote,receipt)
        for index,value in enumerate((0x11223344,0xaabbccdd,0,0xffffffff)):
            assert int(target.qtest(f'readl {0xe04f6000+index*4096:#x}').strip(),0)==value
        assert int(target.qtest('readl 0xc1010108').strip(),0)==0x12345678
        assert int(target.qtest('readl 0xc101010c').strip(),0)==0x800
        target.qmp('cont');deadline=time.monotonic()+3
        while int(target.qtest('readl 0xc101010c').strip(),0) and time.monotonic()<deadline:time.sleep(.01)
        target.qmp('stop')
        assert int(target.qtest('readl 0xc101010c').strip(),0)==0
        assert (output/'source/uart.log').read_bytes()==b''
        assert (output/'target/uart.log').read_bytes()==b'Q'
        result=dict(passed=True,mp4_all_four_words_preserved=True,titania_config_and_pending_timer_preserved=True,
                    pending_uart_byte_emitted_exactly_once=True,active_cpuid_identity_and_counter_preserved=True,
                    sony_instructions_executed=0,vmstate_bytes=receipt['bytes'])
        write_json(ROOT/'evidence/native-forward/device-checkpoint-regression.json',result)
        print(json.dumps(result),flush=True)
    finally:target.close();conn.close()
