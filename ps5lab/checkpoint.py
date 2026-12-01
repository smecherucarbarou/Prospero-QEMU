"""Full QEMU migration checkpoints, captured only while the guest is stopped."""
import os
from pathlib import Path
import tempfile
import time
import socket
import threading
import json
import struct
from .artifacts import STREAM_CHUNK
from .harness import sha256,write_json


def wait_migration(session,timeout=60):
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        result=session.qmp('query-migrate')
        status=result.get('status')
        if status=='completed':return result
        if status in ('failed','cancelled'):
            raise ValueError('QEMU checkpoint migration failed: '+str(result))
        time.sleep(.05)
    session.qmp('migrate_cancel')
    raise TimeoutError('QEMU checkpoint migration exceeded its bounded timeout')


def save_checkpoint(session,remote,path,*,timeout=60):
    """Save a stopped VM and exit its owned QEMU child after migration completes."""
    path=Path(path).resolve();receipt_path=path.with_suffix(path.suffix+'.json')
    if path.exists() or receipt_path.exists():raise FileExistsError('Checkpoint destination already exists')
    status=session.qmp('query-status')
    if status['running']:raise ValueError('QEMU checkpoint requires a stopped guest')
    if 'migration.store-global-state=off' not in session.argv:
        raise ValueError('Checkpoint launch requires -global migration.store-global-state=off; receiver must start paused')
    registers=remote.architectural_registers();counter=session.qmp('query-replay')
    full_registers=session.qmp('human-monitor-command',{'command-line':'info registers'})
    cpu_properties={};cpu_path=session.qmp('query-cpus-fast')[0]['qom-path']
    available={x['name'] for x in session.qmp('qom-list',{'path':cpu_path})}
    for name in ('x-ps5lab-cpuid-masquerade-active','x-ps5lab-cpuid-personality','x-ps5lab-cpuid-queries'):
        if name in available:cpu_properties[name]=session.qmp('qom-get',{'path':cpu_path,'property':name})
    path.parent.mkdir(parents=True,exist_ok=True)
    fd,name=tempfile.mkstemp(prefix='.'+path.name+'-',suffix='.partial',dir=path.parent)
    os.close(fd);partial=Path(name)
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1);listener.settimeout(timeout)
    errors=[];completed=threading.Event();connections=[]
    def receive():
        try:
            with listener.accept()[0] as connection,partial.open('wb') as output:
                connections.append(connection)
                connection.settimeout(.25)
                deadline=time.monotonic()+timeout
                while time.monotonic()<deadline:
                    try:block=connection.recv(STREAM_CHUNK)
                    except socket.timeout:
                        if completed.is_set():break
                        continue
                    if not block:break
                    output.write(block)
                else:raise TimeoutError('Checkpoint stream exceeded bounded timeout')
                output.flush();os.fsync(output.fileno())
        except BaseException as error:errors.append(error)
    worker=threading.Thread(target=receive,daemon=True);worker.start()
    try:
        # Windows QEMU file migration cannot always set its FD nonblocking.
        # A loopback stream preserves the same native migration format.
        session.qmp('migrate',{'uri':f'tcp:127.0.0.1:{listener.getsockname()[1]}'})
        migration=wait_migration(session,timeout)
        if session.qmp('query-status')['running'] or session.qmp('query-replay')!=counter:
            raise ValueError('Guest advanced during stopped checkpoint capture')
        # QEMU retains the TCP channel after completion. Drain it to an idle
        # boundary, then validate the complete native EOF/VM-description trailer
        # before closing the source (Windows may otherwise send an RST).
        completed.set()
        worker.join(5)
        if worker.is_alive():raise TimeoutError('Checkpoint receiver did not finish')
        if errors:raise errors[0]
        with partial.open('rb') as stream:
            if stream.read(4)!=b'QEVM':raise ValueError('Invalid native VM-state header')
            stream.seek(max(0,partial.stat().st_size-(4<<20)));tail=stream.read(4<<20)
        at=tail.rfind(b'\x00\x06')
        if at<0 or len(tail)-at<6 or struct.unpack_from('>I',tail,at+2)[0]!=len(tail)-at-6:
            raise ValueError('Incomplete native checkpoint EOF/description trailer')
        description=json.loads(tail[at+6:])
        if not {'page_size','devices'}<=description.keys():raise ValueError('Invalid checkpoint VM description')
        session.qmp('quit');session.proc.wait(timeout=5)
        receipt=dict(schema='qemu-full-checkpoint-v1',qemu_sha256=sha256(session.argv[0]),
            path=str(path),bytes=partial.stat().st_size,sha256=sha256(partial),
            registers=registers,full_registers_hmp=full_registers,counter=counter,
            migration=migration,resume_verified=False,guest_instructions_executed_during_capture=0)
        receipt['host_debug_runstate_omitted']=True
        receipt['cpu_properties']=cpu_properties
        os.replace(partial,path);write_json(receipt_path,receipt)
        return receipt
    finally:
        listener.close()
        if worker.is_alive():
            for connection in connections:
                try:connection.shutdown(socket.SHUT_RDWR)
                except OSError:pass
            worker.join(2)
        # Never race an active writer on Windows after a failed migration.
        if not worker.is_alive():partial.unlink(missing_ok=True)


def load_checkpoint(session,remote,receipt,*,timeout=60,compatible_sha256=None):
    """Caller creates the same machine with -incoming defer and no CPU execution."""
    path=Path(receipt['path'])
    if (sha256(session.argv[0])!=receipt['qemu_sha256'] and compatible_sha256!=receipt['qemu_sha256']) or sha256(path)!=receipt['sha256']:
        raise ValueError('Checkpoint binary or VM state digest differs')
    if session.qmp('query-status')['running']:raise ValueError('Checkpoint receiver is running')
    reservation=socket.socket();reservation.bind(('127.0.0.1',0));port=reservation.getsockname()[1];reservation.close()
    errors=[]
    def send():
        deadline=time.monotonic()+timeout
        try:
            while True:
                try:connection=socket.create_connection(('127.0.0.1',port),timeout=1);break
                except OSError:
                    if time.monotonic()>=deadline:raise
                    time.sleep(.05)
            with connection,path.open('rb') as source:
                connection.settimeout(timeout)
                while block:=source.read(STREAM_CHUNK):connection.sendall(block)
        except BaseException as error:errors.append(error)
    session.qmp('migrate-incoming',{'uri':f'tcp:127.0.0.1:{port}'})
    worker=threading.Thread(target=send,daemon=True);worker.start()
    migration=wait_migration(session,timeout);worker.join(timeout)
    if worker.is_alive():raise TimeoutError('Checkpoint sender did not finish')
    if errors:raise errors[0]
    if session.qmp('query-status')['running']:raise ValueError('Checkpoint receiver resumed without validation')
    if remote.architectural_registers()!=receipt['registers'] or session.qmp('query-replay')!=receipt['counter']:
        raise ValueError('Checkpoint core registers or icount differ after restore')
    if session.qmp('human-monitor-command',{'command-line':'info registers'})!=receipt['full_registers_hmp']:
        raise ValueError('Checkpoint hidden CPU state differs after restore')
    cpu_path=session.qmp('query-cpus-fast')[0]['qom-path']
    for name,value in receipt.get('cpu_properties',{}).items():
        if session.qmp('qom-get',{'path':cpu_path,'property':name})!=value:
            raise ValueError('Checkpoint CPU personality state differs after restore')
    return migration
