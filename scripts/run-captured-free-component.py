"""Short isolated QEMU component experiment using saved native RAM.

Restores integer core registers through GDB under an authored GDT. This is
explicit test setup, NOT full VM checkpoint/resume and NOT new boot progress.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.gdb_remote import Remote
from ps5lab.harness import ROOT,QemuSession,sha256,tool,write_json
from ps5lab.pmap_batch import model_native_vm_freepages,execute_vm_free_chunk,VM_FREE_START,VM_FREE_END
from ps5lab.native_cr3_lab import reconcile_ad,check_access,record_access
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict
from ps5lab.journal import JsonJournal
from ps5lab.checkpoint import save_checkpoint,load_checkpoint

spec=importlib.util.spec_from_file_location('captured_free',ROOT/'scripts/verify-captured-free-chunks.py')
captured=importlib.util.module_from_spec(spec);sys.modules[spec.name]=captured;spec.loader.exec_module(captured)


def verify_postimages(session,memory,output):
    for index,(region,buffer) in enumerate(memory.captured):
        path=output/f'captured-after-{index}.bin'
        session.qmp('pmemsave',dict(val=region['pa'],size=len(buffer),filename=str(path)))
        if path.read_bytes()!=bytes(buffer):raise ValueError('Component RW/stack postimage differs')
    for region,buffer in zip(memory.pmap_regions,memory.buffers):
        path=output/(region['name']+'-after.bin')
        session.qmp('pmemsave',dict(val=region['pa'],size=len(buffer),filename=str(path)))
        reconcile_ad(memory,region,path.read_bytes())
        if path.read_bytes()!=bytes(buffer):raise ValueError('Component physical owner postimage differs')


def verify_checkpoint(session,remote,memory,output,args,qemu):
    receipt=save_checkpoint(session,remote,output/'checkpoint.vmstate')
    resumed=output/'resumed';resumed.mkdir()
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    copied=[f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off'
            if arg.startswith('socket,id=probe,') else arg for arg in args]
    copied.extend(['-incoming','defer']);other=None;conn=None
    try:
        with QemuSession(qemu,resumed,copied) as receiver:
            conn,_=listener.accept();other=Remote(conn);other.socket.settimeout(10)
            other.log=JsonJournal(resumed/'gdb-events.jsonl')
            migration=load_checkpoint(receiver,other,receipt)
            verify_postimages(receiver,memory,resumed)
            before=other.architectural_registers()
            i=instruction(decoder(),memory.loads,memory.data,before['rip'])
            assert other.memory(i.address,i.size)==bytes(i.bytes)
            effect=predict(i,before,memory.read)
            assert not effect['writes'] and not effect.get('system_effects')
            initial=receiver.qmp('query-replay')['icount']
            assert other.command('s').startswith(('T05','S05'))
            after=other.architectural_registers();assert after==effect['after']
            assert receiver.qmp('query-replay')['icount']==initial+1
            result=dict(passed=True,vmstate_bytes=receipt['bytes'],vmstate_sha256=receipt['sha256'],
                core_and_hidden_registers_preserved=True,icount_preserved=True,
                complete_component_physical_postimages_preserved=True,resumed_component_instructions=1,
                resumed_before=before,resumed_after=after,new_boot_instruction_credit=0,migration=migration)
            write_json(output/'checkpoint-verification.json',result)
            receiver.qmp('quit');receiver.proc.wait(timeout=5)
            return result
    finally:
        listener.close()
        if other:other.log.close();write_json(resumed/'gdb-transcript.json',other.log)
        if conn:conn.close()


def run(stage,batch,output,*,scalar=False,pages=87,next_range_pages=0,checkpoint=False):
    output=output.resolve();output.mkdir(parents=True,exist_ok=False)
    record=json.loads(batch.read_text());memory=captured.restore(stage,record)
    if not 1<=pages<=87:raise ValueError('Component page bound must be 1..87')
    if not 0<=next_range_pages<=256 or next_range_pages and (pages!=87 or scalar):
        raise ValueError('A short next-range experiment requires the complete initial 87-page native component')
    launch=json.loads((stage/'launch.json').read_text())
    old=launch['argv'];qemu=old[0]
    if sha256(qemu)!=launch['qemu_sha256']:raise ValueError('Captured QEMU binary changed')
    nasm=tool('nasm',[])
    loader=output/'component.bin'
    subprocess.run([nasm,'-Werror','-f','bin',str(ROOT/'guest/boot/native-batch-component.asm'),'-o',str(loader)],check=True,timeout=15)
    ready=struct.unpack_from('<Q',loader.read_bytes(),32)[0]
    tables=bytearray(3*4096)
    struct.pack_into('<Q',tables,0,0x40001000|3)
    struct.pack_into('<Q',tables,4096,0x40002000|3)
    struct.pack_into('<Q',tables,8192,0x83)
    tablefile=output/'shim-tables.bin';tablefile.write_bytes(tables)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(15)
    args=['-machine','pc-i440fx-11.0','-accel','tcg,thread=single,one-insn-per-tb=on',
          '-cpu',old[old.index('-cpu')+1],'-m',str(memory.plan['ram_bytes']>>20),'-smp','1',
          '-no-user-config','-nodefaults','-display','none','-serial','none','-monitor','none','-nic','none',
          '-no-reboot','-S','-kernel',str(loader),'-icount','shift=0,align=off,sleep=off',
          '-chardev',f'socket,id=probe,host=127.0.0.1,port={listener.getsockname()[1]},server=off',
          '-gdb','chardev:probe','-d','int,guest_errors','-D','qemu-trace.log']
    if checkpoint:args.extend(['-global','migration.store-global-state=off'])
    def load(path,pa):args.extend(['-device',f'loader,file={str(path).replace(",",",,")},addr={pa:#x},force-raw=on'])
    load(tablefile,0x40000000)
    for segment in memory.plan['segment_mapping']['segments']:
        saved=next((r for r in record['rw_snapshots'] if r['index']==segment['index']),None)
        path=stage/(Path(saved['before']).name if saved else f'segment-{segment["index"]}.bin')
        load(path,segment['staging_physical'])
    for image in record['pmap_before']:load(stage/Path(image['path']).name,image['pa'])
    load(stage/Path(record['stack_snapshot']['before']).name,record['stack_snapshot']['spec']['pa'])
    session=QemuSession(qemu,output,args);remote=None;conn=None;start=time.monotonic()
    try:
        with session:
            conn,_=listener.accept();remote=Remote(conn);remote.socket.settimeout(10)
            remote.log=JsonJournal(output/'gdb-events.jsonl')
            assert remote.command(f'Z1,{ready:x},1')=='OK'
            assert remote.command('c').startswith(('T05','S05'))
            current=remote.architectural_registers();assert current['rip']==ready
            assert remote.command(f'z1,{ready:x},1')=='OK'
            # Exact core ABI is already validated by architectural_registers.
            names=list(current);sizes=[8]*17+[4]*7+[8]*9
            raw=bytearray.fromhex(remote.command('g'));offset=0
            for name,size in zip(names,sizes):
                raw[offset:offset+size]=record['before'][name].to_bytes(size,'little');offset+=size
            assert remote.command('G'+raw.hex())=='OK'
            state=remote.architectural_registers();assert state==record['before']
            memory.native_access_state=state
            initial_count=session.qmp('query-replay')['icount'];events=0;chunks=0;transitions=0
            measured=time.monotonic()
            remaining=pages;pending_next=next_range_pages;chunk_limit=16;range_receipts=[]
            if not scalar:
                for endpoint in (VM_FREE_START,VM_FREE_END):assert remote.command(f'Z1,{endpoint:x},1')=='OK'
            while remaining or pending_next:
                if not remaining:
                    # Follow the original dispatcher into the next phys_avail
                    # slot. No range, cursor or register is supplied by the host.
                    for endpoint in (VM_FREE_START,VM_FREE_END):assert remote.command(f'z1,{endpoint:x},1')=='OK'
                    md=decoder()
                    for _ in range(64):
                        if state['rip']==VM_FREE_START:break
                        if not VM_FREE_START-16<=state['rip']<VM_FREE_END+22:
                            raise ValueError('Component left the native free-range dispatcher')
                        memory.native_access_state=state
                        i=instruction(md,memory.loads,memory.data,state['rip'])
                        assert remote.memory(i.address,i.size)==bytes(i.bytes)
                        record_access(memory,check_access(memory,state,i.address,i.size,'execute'),'execute')
                        def read(at,size):
                            raw=memory.read(at,size);assert remote.memory(at,size)==raw
                            record_access(memory,check_access(memory,state,at,size,'read'),'read')
                            return raw
                        effect=predict(i,state,read)
                        if effect.get('system_effects'):raise ValueError('Unexpected dispatcher control effect')
                        for write in effect['writes']:
                            raw=bytes.fromhex(write['bytes_hex']);at=write['address']
                            record_access(memory,check_access(memory,state,at,len(raw),'write'),'write')
                        assert remote.command('s').startswith(('T05','S05'))
                        state=remote.architectural_registers();assert state==effect['after']
                        for write in effect['writes']:
                            raw=bytes.fromhex(write['bytes_hex']);at=write['address']
                            assert remote.memory(at,len(raw))==raw;memory.write(at,raw)
                        transitions+=1
                    else:raise ValueError('Native free-range dispatcher exceeded short bound')
                    remaining=pending_next;pending_next=0;chunk_limit=128
                    for endpoint in (VM_FREE_START,VM_FREE_END):assert remote.command(f'Z1,{endpoint:x},1')=='OK'
                prediction=model_native_vm_freepages(memory,state,{},max_pages=min(chunk_limit,remaining))
                if prediction is None:raise ValueError(getattr(memory,'vm_free_model_rejection',None))
                if scalar:
                    for _ in range(prediction['events']):
                        assert remote.command('s').startswith(('T05','S05'))
                        state=remote.architectural_registers()
                    assert state==prediction['after']
                else:
                    prediction['entry']=state
                    _,state,_=execute_vm_free_chunk(remote,prediction,{VM_FREE_START,VM_FREE_END})
                    assert state==prediction['after']
                events+=prediction['events'];remaining-=prediction['chunk']['pages'];chunks+=1
                range_receipts.append(prediction['chunk'])
                memory=prediction['memory']
            seconds=time.monotonic()-measured
            actual=session.qmp('query-replay')['icount']-initial_count
            assert actual==events+transitions
            verify_postimages(session,memory,output)
            result=dict(passed=True,scope='Restored integer-only original Sony VM component under authored GDT; not full checkpoint or boot continuation',
                pages=pages+next_range_pages,chunks=chunks,range_receipts=range_receipts,control_mode='RSP single-step' if scalar else 'native continue between boundaries',
                instrumented_native_component_events=events,individually_effect_verified_instructions=transitions,
                new_boot_instruction_credit=0,execution_seconds=seconds,final_rip=state['rip'],
                postimages_verified=True,qemu_sha256=sha256(qemu),wall_seconds=time.monotonic()-start)
            result.update(model_sha256=sha256(ROOT/'ps5lab/pmap_batch.py'),
                          component_runner_sha256=sha256(Path(__file__)),
                          component_shim_sha256=sha256(ROOT/'guest/boot/native-batch-component.asm'),
                          captured_batch_sha256=sha256(batch))
            if checkpoint:result['checkpoint']=verify_checkpoint(session,remote,memory,output,args,qemu)
            else:session.qmp('quit');session.proc.wait(timeout=5)
            write_json(output/'result.json',result);print(json.dumps(result),flush=True)
            return result
    finally:
        listener.close()
        if remote:
            remote.log.close();write_json(output/'gdb-transcript.json',remote.log)
        if conn:conn.close()


if __name__=='__main__':
    parser=argparse.ArgumentParser(__doc__);parser.add_argument('stage',type=Path)
    parser.add_argument('batch',type=Path);parser.add_argument('output',type=Path)
    parser.add_argument('--scalar',action='store_true');parser.add_argument('--pages',type=int,default=87)
    parser.add_argument('--next-range-pages',type=int,default=0)
    parser.add_argument('--checkpoint',action='store_true')
    args=parser.parse_args();run(args.stage,args.batch,args.output,scalar=args.scalar,pages=args.pages,next_range_pages=args.next_range_pages,checkpoint=args.checkpoint)
