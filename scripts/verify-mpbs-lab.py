"""Independent offline replay of raw RSP packets, original ELF and saved RAM."""
import argparse
import bisect
from collections import defaultdict
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.snapshot_store import snapshot_bytes,snapshot_sha256
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,TABLES,make_tables
from ps5lab.globe_handoff import add_low_mapping
from ps5lab.globe_preload import map_ranges
from ps5lab.globe_preload_probe import system_context
from ps5lab.globe_handoff_probe import instruction,decoder
from ps5lab.mpbs_lab import LabMemory,map_lab,FRONTIER,READ,STATE
from ps5lab.pmap_lab import PmapMemory,prepare_pmap,rep_interval
from ps5lab.paging_diagnostics import compare_tables
from ps5lab.paging_harness import diagnose
from ps5lab.elf_contract import inspect_elf64
from ps5lab.x86_effects import verify
from ps5lab.mpbs_trace import compare_prefix_trace
from ps5lab.debugextn import interrupt_gate
import struct

VERIFIER_SHA256=sha256(Path(__file__))


def batch_count_receipts(path,before,after):
    """Bind adjacent measured counters to raw QMP replies, without a large parse."""
    import mmap
    with Path(path).open('rb') as source,mmap.mmap(source.fileno(),0,access=mmap.ACCESS_READ) as raw:
        rows=[]
        for match in re.finditer(rb'"return":\s*(\{[^{}]*"icount"[^{}]*\})',raw):
            reply=json.loads(match.group(1))
            if set(reply)=={'icount','mode'} and reply['mode']=='none':
                rows.append((match.start(),reply['icount']))
    pairs=[dict(before_offset=a[0],after_offset=b[0],before=a[1],after=b[1],events=b[1]-a[1])
           for a,b in zip(rows,rows[1:]) if (a[1],b[1])==(before,after)]
    if after<=before or len(pairs)!=1:raise ValueError('QMP batch counters lack one unique adjacent pair')
    return pairs[0]

def load_module(name,path):
    spec=importlib.util.spec_from_file_location(name,path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    return module


prior=load_module('mpbs_prior',ROOT/'scripts/verify-globe-preload.py')


class CapturedRegisters:
    """Retain the original RSP reply, without retaining a second register dict."""
    __slots__=('packet',)
    def __init__(self,packet):
        prior.decode_registers(packet)  # Validate every reply, including unused ones.
        self.packet=packet
    def __getitem__(self,key):return prior.decode_registers(self.packet)[key]
    def __eq__(self,other):
        if isinstance(other,CapturedRegisters):other=prior.decode_registers(other.packet)
        return prior.decode_registers(self.packet)==other


def read_json(path,*,share_registers=False):
    previous=None;keys=frozenset(('rax','rip','eflags','cr3'))
    def registers(value):
        nonlocal previous
        if keys.issubset(value) and all(type(x) is int for x in value.values()):
            if previous is not None and value==previous and tuple(value)==tuple(previous):return previous
            previous=value
        return value
    kwargs=dict(object_hook=registers) if share_registers else {}
    if path.exists() and path.stat().st_size>128<<20:
        raise ValueError('Capture exceeds in-memory replay limit; use bounded offline inspection, never json.loads a multi-GiB capture')
    if path.exists():return json.loads(path.read_text(),**kwargs)
    with gzip.open(Path(str(path)+'.gz'),'rb') as source:
        raw=source.read((128<<20)+1)
    if len(raw)>128<<20:raise ValueError('Capture exceeds in-memory replay limit; bounded replay required')
    return json.loads(raw,**kwargs)


def group_execution_pairs(steps,pairs):
    """Bind every sub-stop of a chunk to the original RSP event sequence."""
    source=iter(pairs);grouped=[]
    for step in steps:
        stops=step.get('execution_stops')
        if stops is None:
            grouped.append(next(source));continue
        if not stops or step['mode']!='native-pmap-batch':raise ValueError('Invalid chunk stop history')
        first=None;previous=step['before']
        for stop in stops:
            one=next(source);two=next(source)
            assert one['mode']=='s' and two['mode']=='c'
            assert one['before']==previous and one['after']==stop['stepped']==two['before']
            assert two['after']==stop['after']
            assert one['stop']==stop['step_packet'] and two['stop']==stop['stop_packet']
            if first is None:first=one
            previous=stop['after']
        assert previous==step['after']
        grouped.append(dict(mode='c',before=first['before'],after=two['after'],
                            start=first['start'],end=two['end'],stop=two['stop']))
    if next(source,None) is not None:raise ValueError('Unaccounted RSP execution events')
    return grouped


def read_bytes(path):
    return path.read_bytes() if path.exists() else gzip.decompress(Path(str(path)+'.gz').read_bytes())


def verify_capture(directory):
    free_model=None;free_model_sha256=None
    directory=Path(directory);r=read_json(directory/'report.json',share_registers=True);run=Path(r['run_dir'])
    assert sha256(KERNEL)==EXPECTED and r['original_unchanged'] and r['qemu_unchanged']
    assert not r.get('observer_error') and not r['timeout_reached'] and not r['trace_limit_reached']
    assert r['qemu_process_count']==1 and r['qemu_exit_code']==0
    h=r['handoff'];plan=h['plan'];cfg=read_json(directory/'config.json')
    if plan.get('native_cr3_arena_reservation'):
        from ps5lab.globe_preload import validate_native_cr3_reservation
        assert validate_native_cr3_reservation(plan,(run/'preload_path.bin').read_bytes()[:plan['preload_bytes']])
    manifest=read_json(directory/'manifest.json')
    transcript=read_json(directory/'gdb-transcript.json')
    assert len(transcript)%2==0
    tmr_events=r.get('sony_tmr_hle_events',[]);cpuid_events=r.get('sony_cpuid_hle_events',[])
    hle_events=tmr_events+cpuid_events
    assert not tmr_events or h['plan'].get('sony_tmr_hle_continue') is True
    assert not cpuid_events or h['plan'].get('sony_cpuid_hle_continue') is True
    cpuid_qmp=read_json(directory/'qmp.json') if cpuid_events else None
    hle_packets=iter(hle_events);last_packet=None
    exchanges=[]
    for req,rep in zip(transcript[::2],transcript[1::2]):
        assert set(req)=={'send'} and set(rep)=={'receive'}
        command=req['send']
        assert not command.startswith(('M','X','P','Z0')) and command!='D'
        if command=='g':last_packet=rep['receive']
        if command.startswith('G'):
            event=next(hle_packets)
            assert prior.decode_registers(last_packet)==event['before']
            packet=bytearray.fromhex(last_packet)
            for name,index in (('rax',0),('rsp',7),('rip',16)):
                packet[index*8:index*8+8]=event['after'][name].to_bytes(8,'little')
            assert command=='G'+packet.hex() and rep['receive']=='OK'

        exchanges.append((req['send'],rep['receive']))
    assert next(hle_packets,None) is None
    del transcript
    events=[];reads=defaultdict(list);pending=None;last=None
    for pos,(command,reply) in enumerate(exchanges):
        if command in ('s','c'):
            assert pending is None and reply.startswith(('T05','S05'))
            pending=(command,last,pos,reply)
        elif command=='g':
            state=CapturedRegisters(reply)
            if pending:
                mode,before,start,stop=pending
                events.append(dict(mode=mode,before=before,after=state,start=start,end=pos,stop=stop));pending=None
            last=state
        elif command.startswith('m'):
            at,size=(int(x,16) for x in command[1:].split(','));raw=bytes.fromhex(reply)
            assert len(raw)==size
            reads[(at,raw)].append(pos)
    assert pending is None
    assert events[0]['after']['rip']==h['loader_start'] and events[1]['after']==r['entry_registers']
    fast=r.get('fast_prefix')
    pairs=events[3 if fast else 2:]
    cr3_pair=pairs.pop() if r.get('native_cr3_transition') else None
    fault_pair=pairs.pop() if r.get('native_page_fault') else None
    if any('execution_stops' in step for step in r['steps']):pairs=group_execution_pairs(r['steps'],pairs)
    assert len(pairs)==len(r['steps'])
    def observed(at,raw,start,end):
        positions=reads[(at,raw)];n=bisect.bisect_right(positions,start)
        return n<len(positions) and positions[n]<end
    cpuid=read_json(Path(plan.get('ram_profile_directory',ROOT/'evidence/globe700-sony-msr/profiles'))/'cpuid-hypervisor-profile.json')
    system=system_context(cpuid)
    if plan.get('sony_tmr_hle_continue'):system['_sony_tmr_hle_continue']=True
    if plan.get('native_xstate_receipts'):system['_native_xstate_receipts']=True
    system.update(_sony_msr_experiment=True,_sony_shadow={n:0 for n in range(0xc000010f,0xc0000118)})
    c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();md=decoder()
    memory=(PmapMemory if h.get('pmap_mapping_laboratory') else LabMemory)(c,data,h['words'],plan,(run/'preload_path.bin').read_bytes()[:plan['preload_bytes']])
    retired=0;partial=0;returns=[];write_regions=[];frontier=None;branches=[];call_stack=[];completed_calls=[];pmap=False
    def system_effects(effects):
        for change in effects:
            if change['kind'] in ('gdt','idt'):
                system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
            elif change['kind']=='synthetic-sony-msr':system['_sony_shadow'][change['msr']]=change['value']
            elif change['kind']=='architectural-msr':system.setdefault('_architectural_msr',{})[change['msr']]=change['value']
    prefix_count=0
    if fast:
        refdir=Path(fast['reference_directory']);ref=read_json(refdir/'report.json')
        assert read_json(refdir/'independent-verification.json')['passed']
        checkpoint=fast.get('checkpoint_rip',FRONTIER)
        checkpoint_index=next(n for n,s in enumerate(ref['steps']) if s['rip']==checkpoint)
        prefix=ref['steps'][:checkpoint_index]
        prefix_trace=read_bytes(directory/'qemu-trace.log')[fast['trace_start']:].decode()
        checked=compare_prefix_trace(prefix_trace,prefix,checkpoint)
        prefix_count=checked['cross_checked_original_instruction_count']
        assert prefix_count==fast['retired_original_prefix']
        expected_checkpoint=ref['steps'][checkpoint_index]['before']
        assert events[2]['mode']=='c' and events[2]['after']==fast['frontier_registers']==expected_checkpoint
        for step in prefix:
            if step['rip']==0xffffffff80bca010 and step['after']['rip']==0xffffffff80aa3480:pmap=True
            if step['mnemonic']=='call':call_stack.append(dict(entry=step['after']['rip'],return_rip=step['rip']+len(bytes.fromhex(step['bytes_hex'])),call_rip=step['rip']))
            elif step['mnemonic'] in ('ret','retfq') and call_stack:
                call=call_stack.pop();assert call['return_rip']==step['after']['rip']
            system_effects(step.get('system_effects',[]))
            for w in step['writes_after']:
                at=w['address'];raw=bytes.fromhex(w['bytes_hex']);memory.write(at,raw);write_regions.append((at,raw))
        changed={a for at,raw in write_regions for a in range(at,at+len(raw))}
        for command,reply in exchanges[events[2]['end']+1:pairs[0]['start']]:
            if command.startswith('m'):
                at,size=(int(x,16) for x in command[1:].split(','));raw=bytes.fromhex(reply)
                if all(a in changed for a in range(at,at+size)):
                    assert raw==bytes(memory.changed[a] for a in range(at,at+size))
                    changed.difference_update(range(at,at+size))
        assert not changed
    from ps5lab.experimental_hv.sony_tmr_hle import SonyTmrHle
    hle=SonyTmrHle();hle_index=0;bios_index=0;acpi_count=0;elf_bulk=[];vm_boot_index=0
    for index,(step,pair) in enumerate(zip(r['steps'],pairs)):
        memory.native_access_state=step['before']
        previous=(r['steps'][index-1]['after'] if index else fast['frontier_registers'] if fast else r['entry_registers'])
        while hle_index<len(hle_events) and hle_events[hle_index]['before']==previous:
            event=hle_events[hle_index]
            class ReplayRemote:
                def memory(self,at,n):return memory.read(at,n)
                def command(self,c):
                    if c=='g':return bytes(1024).hex()
                    assert c.startswith('G');return 'OK'
                def architectural_registers(self):return event['after']
            original=instruction(md,memory.loads,data,previous['rip'])
            if event['mode']=='experimental-sony-cpuid-hle':
                from ps5lab.experimental_hv.sony_cpuid_hle import validate_event
                assert original.bytes.hex()=='0f01d9'
                validate_event(event,memory,system,cpuid_qmp)
            else:
                assert hle.apply(ReplayRemote(),previous,original,memory)==event['after']
                assert hle.events[-1]==event
            if previous['rip']==0xffffffff8050b6f0:
                call=call_stack.pop();assert call['return_rip']==event['after']['rip']
            previous=event['after'];hle_index+=1
        assert pair['before']==step['before'] and pair['after']==step['after']
        assert step['before']==previous
        insn=instruction(md,memory.loads,data,step['rip']);assert insn.bytes.hex()==step['bytes_hex']
        if step['mode']=='native-cr3-kernel-map-lab':
            from ps5lab.native_cr3_lab import plan_extension,backing,NEXT_RIP,physical_regions
            assert pair['mode']=='s' and insn.address==0xffffffff80aa44ac and insn.bytes.hex()=='0f22da'
            assert plan['native_cr3_kernel_map_lab']['enabled'] is True
            memory.cr3_system=system
            layout,extension=plan_extension(memory,(run/'tables.bin').read_bytes(),step['before'],plan['native_cr3_kernel_map_lab']['mode'])
            for key,value in extension.items():assert step['extension'][key]==value,(key,value)
            for image in step['extension']['table_preimages']:
                assert Path(image['path']).read_bytes()==layout.original[image['pa']]
                assert sha256(image['path'])==image['sha256']
                assert image['owner'] in memory.pmap_regions
            code=step['extension']['code_backing']
            assert Path(code['path']).read_bytes()==memory.read(code['va'],4096)
            assert sha256(code['path'])==code['sha256']
            assert code['pa']==backing(memory,(run/'tables.bin').read_bytes(),step['before'],NEXT_RIP,'execute')['pa']
            if 'tmr_continuation_pages' in extension:
                readbacks=step['extension']['tmr_code_readbacks']
                assert len(readbacks)==len(extension['tmr_continuation_pages'])
                for page,image in zip(extension['tmr_continuation_pages'],readbacks):
                    assert image['pa']==page['pa'] and sha256(image['path'])==page['original_sha256']
                    assert Path(image['path']).read_bytes()==memory.read(page['va'],4096)
            if 'loader_continuity_segments' in extension:
                from ps5lab.pmap_batch import expected_segment
                images=step['extension']['loader_continuity_readbacks']
                assert len(images)==len(extension['loader_continuity_segments'])
                for item,image in zip(extension['loader_continuity_segments'],images):
                    assert sha256(image['path'])==item['expected_sha256']==image['sha256']
                    assert Path(image['path']).read_bytes()==expected_segment(item['segment'],memory)
            qtest=(run/'qtest.log').read_text()
            commands=[]
            for edit in extension['edits']:
                value=int.from_bytes(bytes.fromhex(edit['after_hex']),'little')
                commands.append(f'> writeq {edit["pa"]:#x} {value:#x}')
                for region,buffer in zip(memory.pmap_regions,memory.buffers):
                    if region['pa']<=edit['pa']<region['pa']+region['size']:
                        off=edit['pa']-region['pa'];assert buffer[off:off+8].hex()==edit['before_hex']
                        buffer[off:off+8]=bytes.fromhex(edit['after_hex']);break
            assert sorted(line for line in qtest.splitlines() if line.startswith('> '))==sorted(commands)
            for pa,raw in layout.pages.items():assert (run/f'cr3-after-{pa:08x}.bin').read_bytes()==raw
            assert step['after']==dict(step['before'],rip=NEXT_RIP,cr3=step['before']['rdx'])
            assert diagnose(physical_regions(memory),step['after'],40,NEXT_RIP,6,access='execute')==step['extension']['fetch_after']
            memory.active_cr3=True;memory.cr3_access_entries={};retired+=1
            continue
        if step['mode']=='native-pmap-batch':
            from ps5lab.pmap_batch import expected_segment,difference,calibration_reference,model_native_scan,SCAN_END,model_native_sysinit_sort,SYSINIT_SORT_END
            assert pair['mode']=='c' and step['icount_after']>step['icount_before']
            assert step['instrumented_instruction_events']==step['icount_after']-step['icount_before']
            receipt=batch_count_receipts(directory/'qmp.json',step['icount_before'],step['icount_after'])
            assert receipt['events']==step['instrumented_instruction_events']
            scan=None
            if 'scan_semantics' in step:
                from ps5lab.native_cr3_lab import reconcile_ad
                sorting=step['scan_semantics'].get('kind')=='sysinit-ordering'
                vm_pages=step['scan_semantics'].get('kind')=='vm-page-initialization'
                free_pages=step['scan_semantics'].get('kind')=='vm-free-pages'
                if step['scan_semantics'].get('kind')=='native-integer-window':
                    from ps5lab.native_window import model_native_window
                    scan=model_native_window(memory,step['before'],system);target=scan['target'] if scan else None
                elif step['scan_semantics'].get('kind')=='native-invlpg-range':
                    from ps5lab.pmap_batch import model_native_invlpg
                    scan=model_native_invlpg(memory,step['before'],system);target=scan['target'] if scan else None
                elif free_pages:
                    if free_model is None:
                        # Load replay's source afresh, independently of an
                        # observer module retained by the long-running runner.
                        free_model=load_module('ps5lab._native_freepages_replay',ROOT/'ps5lab/pmap_batch.py')
                        free_model_sha256=sha256(ROOT/'ps5lab/pmap_batch.py')
                    scan=free_model.model_native_vm_freepages(memory,step['before'],system,
                        progress=lambda n,pc:write_json(directory/'vm-free-pages-independent-progress.json',
                            dict(predicted_events=n,rip=pc,independent_replay_pending=True)))
                    target=scan['target'] if scan else free_model.VM_FREE_END
                elif vm_pages:
                    from ps5lab.pmap_batch import model_native_vm_pages,VM_PAGE_INIT_END
                    scan=model_native_vm_pages(memory,step['before'],system);target=VM_PAGE_INIT_END
                else:
                    scan=(model_native_sysinit_sort if sorting else model_native_scan)(memory,step['before'],system)
                    target=SYSINIT_SORT_END if sorting else SCAN_END
                assert scan
                expected=dict(events=scan['events'],after=scan['after'],code=scan['code'],**(dict(kind=scan['kind']) if 'kind' in scan else {}))
                # Historical full-range captures predate the chunk receipt.
                if 'chunk' in step['scan_semantics']:expected['chunk']=scan['chunk']
                assert step['scan_semantics']==expected
                if step.get('execution_stops'):
                    assert [s['after'] for s in step['execution_stops']]==[b['after'] for b in scan['boundaries']]
                assert step['target']==target and step['after']==scan['after'] and not step['fault']
                assert step['instrumented_instruction_events']==scan['events']
                for code in scan['code']:
                    assert observed(code['rip'],bytes.fromhex(code['bytes_hex']),pairs[index-1]['end'],pair['start'])
            if step['calibration']:
                calibration=calibration_reference();assert calibration==step['calibration']
                assert step['before']==calibration['before'] and step['after']==calibration['after']
                assert step['instrumented_instruction_events']==calibration['count']
            edits=[]
            for saved in step['rw_snapshots']:
                segment=next(s for s in h['segment_mapping']['segments'] if s['index']==saved['index'])
                assert 'W' in segment['permissions']
                raw_before=snapshot_bytes(saved['before']);raw_after=snapshot_bytes(saved['after'])
                assert raw_before==expected_segment(segment,memory)
                if scan:assert raw_after==expected_segment(segment,scan['memory'])
                assert snapshot_sha256(saved['before'])==saved['before_sha256'] and snapshot_sha256(saved['after'])==saved['after_sha256']
                edits+=difference(segment['link_vaddr'],raw_before,raw_after)
            if scan and 'stack' in scan:
                from ps5lab.pmap_batch import native_batch_stack
                from ps5lab.pmap_lab import read_bulk_model
                saved=step['stack_snapshot'];stack=native_batch_stack(memory,step['before'])
                assert saved['spec']==stack==scan['stack']
                raw_before=snapshot_bytes(saved['before']);raw_after=snapshot_bytes(saved['after'])
                assert snapshot_sha256(saved['before'])==saved['before_sha256'] and snapshot_sha256(saved['after'])==saved['after_sha256']
                assert raw_before==read_bulk_model(memory,stack['va'],stack['size'])
                assert raw_after==read_bulk_model(scan['memory'],stack['va'],stack['size'])
                edits+=difference(stack['va'],raw_before,raw_after)
            else:assert not step.get('stack_snapshot')
            assert edits==step['writes_after']
            for edit in edits:
                raw=bytes.fromhex(edit['bytes_hex']);memory.write(edit['address'],raw);write_regions.append((edit['address'],raw))
            before_ad=[];after_ad=[]
            for saved,post,buffer,region in zip(step['pmap_before'],step['pmap_after'],memory.buffers,memory.pmap_regions):
                if scan:
                    hardware=reconcile_ad(memory,region,snapshot_bytes(saved['path']));before_ad.extend(hardware)
                    predicted=scan['memory'].buffers[memory.pmap_regions.index(region)]
                    for change in hardware:
                        at=change['pa']-region['pa'];assert int.from_bytes(predicted[at:at+8],'little')==change['before']
                        predicted[at:at+8]=change['after'].to_bytes(8,'little')
                    after_ad.extend(reconcile_ad(scan['memory'],region,snapshot_bytes(post['path'])))
                assert snapshot_sha256(saved['path'])==hashlib.sha256(buffer).hexdigest()==saved['sha256']
                assert snapshot_sha256(post['path'])==post['sha256'];buffer[:]=snapshot_bytes(post['path'])
            if scan:
                assert before_ad==step['scan_before_ad'] and after_ad==step['scan_after_ad']
                memory.cr3_access_entries=scan['memory'].cr3_access_entries
            fault=step.get('fault')
            if fault:
                assert fault['handler_rip']==step['after']['rip'] and fault['handler_instructions_executed']==0
                original=instruction(md,memory.loads,data,fault['fault_rip'])
                assert fault['original_instruction_hex'].startswith(original.bytes.hex())
                assert memory.read(fault['frame_address'],len(bytes.fromhex(fault['frame_hex']))).hex()==fault['frame_hex']
                assert step['after']['cr2']==fault['cr2']
            else:assert step['after']['rip']==step['target']
            # The full prediction has been reconciled into memory. Release it
            # before another batch needs a copy of the VM/ELF byte model.
            scan=None
            continue
        if step['mode']=='owned-rep-qmp-snapshot':
            assert pair['mode']=='c' and insn.mnemonic=='rep stosq'
            before=step['before'];after=step['after'];span=rep_interval(before)
            iterations=before['rcx']-after['rcx'];assert iterations==step['rep_iterations']>0
            assert span==step['intended_interval'] and span['df']==0
            size=iterations*8;found=memory.region(before['rdi'],size)
            original=None
            if step.get('original_elf_owner'):
                from ps5lab.pmap_lab import elf_bulk_owner,read_bulk_model
                assert getattr(memory,'active_cr3',False)
                assert before['cs']&3==0 and before['eflags']&0x10300==0
                assert observed(insn.address,bytes(insn.bytes),pairs[index-1]['end'],pair['start'])
                original=elf_bulk_owner(memory,before['rdi'],size)
                assert original==step['original_elf_owner'] and iterations==before['rcx']
                region=original
            else:
                assert found;region,buffer=found
            if region.get('owner')=='observed-native-vm-boot-selection':
                assert before['cs']&3==0 and before['eflags']&0x10300==0
            pattern=before['rax'].to_bytes(8,'little')
            if getattr(memory,'active_cr3',False):
                from ps5lab.native_cr3_lab import check_access,record_access
                walks=[dict(access='execute',walk=check_access(memory,before,insn.address,insn.size,'execute'))]
                for at in range(before['rdi'],before['rdi']+size,4096):
                    walks.append(dict(access='write',walk=check_access(memory,before,at,min(4096,before['rdi']+size-at),'write')))
                assert walks==step['native_cr3_walks']
                if original:
                    for row in walks[1:]:
                        for part in row['walk']['parts']:
                            w=part['walk']
                            assert w['effective_writable'] and not w['effective_user']
                            assert w['physical_address']==region['pa']+w['virtual_address']-region['va']
                for row in walks:record_access(memory,row['walk'],row['access'])
            assert step['bulk_write']==dict(address=before['rdi'],physical=region['pa']+before['rdi']-region['va'],size=size,pattern_hex=pattern.hex())
            snap=step['snapshots'];raw_before=Path(snap['before']).read_bytes();raw_after=Path(snap['after']).read_bytes()
            assert raw_before==(read_bulk_model(memory,before['rdi'],size) if original else memory.read(before['rdi'],size)) and raw_after==pattern*iterations
            assert hashlib.sha256(raw_before).hexdigest()==snap['before_sha256'] and hashlib.sha256(raw_after).hexdigest()==snap['after_sha256']
            assert after['rdi']==before['rdi']+size
            for key,value in before.items():
                if key not in ('rip','rdi','rcx','rsp','eflags','cr2'):assert after[key]==value
            memory.fill(before['rdi'],size,pattern)
            if original:
                write_regions.append((before['rdi'],raw_after))
                elf_bulk.append(dict(step_index=index,rip=insn.address,bytes_hex=insn.bytes.hex(),
                    before=before,after=after,address=before['rdi'],physical=step['bulk_write']['physical'],size=size,
                    original_elf_owner=original,walks=walks,before_sha256=snap['before_sha256'],
                    after_sha256=snap['after_sha256'],snapshots=snap))
            complete=after['rcx']==0 and after['rip']==insn.address+insn.size
            assert complete==step['retired']
            if complete:
                assert after['rsp']==before['rsp'] and after['cr2']==before['cr2'] and after['eflags']==before['eflags']&~0x10000
                retired+=1
            else:
                f=step['fault'];assert after['cr2']==before['rdi']+size and after['rip']==f['gate']['target']
                assert f['gate']==interrupt_gate(bytes.fromhex(f['descriptor_hex']),14,system['idt_limit'])
                frame=bytes.fromhex(f['frame_hex']);error,rip,cs,flags,rsp,ss=struct.unpack('<6Q',frame)
                assert (error,rip,cs,flags,rsp,ss)==(2,before['rip'],before['cs'],before['eflags']|0x10000,before['rsp'],before['ss'])
                assert after['rsp']==f['frame_address'] and memory.read(f['frame_address'],48).hex()==f['stack_before_hex']
                assert observed(f['frame_address'],frame,pair['end'],len(exchanges))
                memory.write(f['frame_address'],frame);write_regions.append((f['frame_address'],frame));partial+=1
            continue
        for edit in step.get('alias_hardware_ad',[]):
            assert memory.read(edit['address'],len(bytes.fromhex(edit['before_hex']))).hex()==edit['before_hex']
            assert memory.reconcile_table_alias(edit['address'],bytes.fromhex(edit['after_hex']))==edit
        mode='c' if step['mode'] in ('rep-to-end-hardware-breakpoint','frontier-read-watchpoint') else 's'
        assert pair['mode']==mode
        if getattr(memory,'active_cr3',False):
            from ps5lab.native_cr3_lab import check_access,record_access
            record_access(memory,check_access(memory,step['before'],insn.address,insn.size,'execute'),'execute')
            assert observed(insn.address,bytes(insn.bytes),pairs[index-1]['end'],pair['start'])
            for kind,rows in [('read',step['reads']),('write',step['writes_after'])]:
                for row in rows:
                    result=check_access(memory,step['before'],row['address'],len(bytes.fromhex(row['bytes_hex'])),kind)
                    record_access(memory,result,kind)
                    size=len(bytes.fromhex(row['bytes_hex']))
                    if kind=='write' and size>4096 and plan.get('native_elf_bulk_access') and not memory.region(row['address'],size):
                        at=row['address']
                        owners=[s for s in h['segment_mapping']['segments'] if 'W' in s['permissions']
                                and 'X' not in s['permissions'] and s['link_vaddr']<=at
                                and at+size<=s['link_vaddr']+s['memory_bytes']]
                        assert len(owners)==1 and size<=65536
                        owner=owners[0];physical=owner['staging_physical']+at-owner['link_vaddr']
                        assert result['allowed']
                        for part in result['parts']:
                            w=part['walk']
                            assert w['effective_writable'] and not w['effective_user']
                            assert w['physical_address']==physical+w['virtual_address']-at
                        preimage=next(w for w in step['writes_before'] if w['address']==at)
                        elf_bulk.append(dict(step_index=index,rip=step['rip'],bytes_hex=step['bytes_hex'],
                            before=step['before'],after=step['after'],address=at,physical=physical,size=size,
                            original_elf_owner=owner,walk=result,
                            before_sha256=hashlib.sha256(bytes.fromhex(preimage['bytes_hex'])).hexdigest(),
                            after_sha256=hashlib.sha256(bytes.fromhex(row['bytes_hex'])).hexdigest()))
        cache={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
        def cached(at,size):
            for (base,length),raw in cache.items():
                if base<=at and at+size<=base+length:return raw[at-base:at-base+size]
            raise AssertionError('Missing observed read')
        start=pairs[index-1]['end'] if index else events[2 if fast else 1]['end']
        end=pairs[index+1]['start'] if index+1<len(pairs) else len(exchanges)
        for (at,size),raw in cache.items():
            memory.check(at,size)
            assert observed(at,raw,start,pair['start'])
            assert memory.read(at,size)==raw
        if 'debug_hmp_before' in step:
            assert plan.get('sony_tmr_hle_continue')
            assert json.dumps(step['debug_hmp_before']) in read_bytes(directory/'qmp.json').decode()
            measured={}
            if insn.mnemonic=='mov':
                for n in (0,1,2,3,6,7):
                    match=re.search(f'DR{n}'+r'=([0-9a-f]{16})',step['debug_hmp_before'],re.I)
                    assert match;measured[f'dr{n}']=int(match[1],16)
                system['_debug_registers']=measured
            else:
                assert insn.mnemonic in ('sgdt','sidt','sldt','str')
                for label in ('GDT','IDT'):
                    match=re.search(label+r'=\s*([0-9a-f]+)\s+([0-9a-f]+)',step['debug_hmp_before'],re.I)
                    assert match
                    measured[label.lower()+'_base']=int(match[1],16);measured[label.lower()+'_limit']=int(match[2],16)
                for label in ('LDT','TR'):
                    match=re.search(label+r'\s*=\s*([0-9a-f]+)',step['debug_hmp_before'],re.I)
                    assert match;measured[label.lower()]=int(match[1],16)
                system['_descriptor_registers']=measured
        if 'lbr_hmp_before' in step:
            assert json.dumps(step['lbr_hmp_before']) in read_bytes(directory/'qmp.json').decode()
            assert plan.get('sony_tmr_hle_continue') and insn.mnemonic=='rdmsr'
            measured={}
            for msr in (0x1db,0x1dc,0x1dd,0x1de):
                match=re.search(f'PS5LAB_ARCH_MSR_{msr:x}='+r'([0-9a-f]{16})',step['lbr_hmp_before'],re.I)
                assert match;measured[msr]=int(match[1],16)
            system['_legacy_lbr']=measured
        if insn.mnemonic=='rdtsc':assert 'native_tsc_receipt' in step
        if 'native_tsc_receipt' in step:
            sample=step['native_tsc_receipt'];assert plan.get('native_tsc_receipts') and insn.mnemonic=='rdtsc'
            raw=read_bytes(directory/'qemu-trace.log')[sample['start']:sample['end']].decode()
            assert raw==sample['text']
            values=re.findall(r'PS5LAB_NATIVE_RDTSC rip=([0-9a-f]{16}) value=([0-9a-f]{16})',raw)
            assert values==[(f'{insn.address:016x}',f'{sample["value"]:016x}')]
            assert sample['rip']==insn.address
            system['_native_tsc_sample']=dict(rip=sample['rip'],value=sample['value'])
        effect=verify(insn,step['before'],step['after'],cached,step['writes_after'],system_state=system)
        if 'cpuid_personality_queries' in step:
            assert cpuid_events and insn.mnemonic=='cpuid'
            audit=step['cpuid_personality_queries'];a=audit['before'];b=audit['after']
            assert a['property']==b['property']=='x-ps5lab-cpuid-queries' and b['value']==a['value']+1
            assert cpuid_qmp[a['event_index']]=={'return':a['value']} and cpuid_qmp[b['event_index']]=={'return':b['value']}
            assert cpuid_events[-1]['detail']['reads'][-1]['event_index']<a['event_index']<b['event_index']
        assert effect.get('system_effects',[])==step.get('system_effects',[])
        for change in effect.get('system_effects',[]):
            if change['kind']=='tsc-aux':
                assert plan.get('native_xstate_receipts') and insn.mnemonic=='wrmsr' and step['before']['rcx']&0xffffffff==0xc0000103
                audit=step['native_tsc_aux_readback'];a=audit['before'];b=audit['after']
                assert a['property']==b['property']=='x-ps5lab-tsc-aux' and b['value']==change['value']
                assert cpuid_qmp[a['event_index']]=={'return':a['value']} and cpuid_qmp[b['event_index']]=={'return':b['value']}
                assert a['event_index']<b['event_index']
            if change['kind']=='fpu-control':
                assert plan.get('native_xstate_receipts') and insn.mnemonic in ('fninit','fldcw','ldmxcsr')
                audit=step['native_fpu_readback'];a=audit['before'];b=audit['after']
                assert a['property']==b['property']=='x-ps5lab-fpu-control' and a['event_index']<b['event_index']
                assert cpuid_qmp[a['event_index']]=={'return':a['value']} and cpuid_qmp[b['event_index']]=={'return':b['value']}
                expected_fpu=json.loads(a['value']);expected_fpu.update(change['updates'])
                assert json.loads(b['value'])==expected_fpu
            if change['kind']=='xcr0':
                assert plan.get('native_xstate_receipts') and insn.mnemonic=='xsetbv'
                audit=step['native_xcr0_readback'];a=audit['before'];b=audit['after']
                assert a['property']==b['property']=='x-ps5lab-xcr0' and b['value']==change['value']
                assert cpuid_qmp[a['event_index']]=={'return':a['value']} and cpuid_qmp[b['event_index']]=={'return':b['value']}
                assert a['event_index']<b['event_index']
                system['_xcr0']=b['value']
            if change['kind']=='architectural-msr' and change['msr']==0x1d9:
                assert json.dumps(step['system_hmp_after']) in read_bytes(directory/'qmp.json').decode()
                match=re.search(r'PS5LAB_ARCH_MSR_1d9=([0-9a-f]{16})',step['system_hmp_after'],re.I)
                assert match and int(match[1],16)==change['value']
        system_effects(effect.get('system_effects',[]))
        for w in step['writes_after']:
            at=w['address'];raw=bytes.fromhex(w['bytes_hex']);memory.check(at,len(raw),True)
            if plan.get('mp4_assist_mmio') and memory.mp4_offset(at,len(raw)) is not None:
                tx=step['mp4_write_trace'];fragment=read_bytes(directory/'qemu-trace.log')[tx['start']:tx['end']].decode()
                assert fragment==tx['text']
                values=re.findall(r'PS5LAB_MP4_WRITE offset=([0-9a-f]{4}) value=([0-9a-f]{8}) size=4',fragment)
                assert values==[(f'{memory.mp4_offset(at,len(raw)):04x}',f'{int.from_bytes(raw,"little"):08x}')]
            if plan.get('titania_uart_compat') and at==0xffffafe1c1010104:
                tx=step['titania_tx_trace']
                fragment=read_bytes(directory/'qemu-trace.log')[tx['start']:tx['end']].decode()
                assert fragment==tx['text']
                values=re.findall(r'ps5lab_titania_write offset=0x4 value=0x([0-9a-f]+) size=4',fragment)
                assert len(values)==1 and int(values[0],16).to_bytes(4,'little')==raw
            else:assert observed(at,raw,pair['end'],end)
            memory.write(at,raw);write_regions.append((at,raw))
        if insn.address==0xffffffff80bcaad8 and plan.get('native_msgbuf_owner'):
            from ps5lab.pmap_lab import native_msgbuf_spec
            ram_at_carve=read_json(Path(plan['ram_profile_directory'])/'ram-report.json')
            saved=r['native_msgbuf_allocation'];region=native_msgbuf_spec(memory,r['steps'][:index+1],ram_at_carve,r['application_allocation_result'])
            assert region==saved['region'] and not saved['allocation_created_by_host'] and not saved['mapping_added'] and not saved['initialization_supplied']
            raw=Path(saved['path']).read_bytes();assert len(raw)==region['size'] and sha256(saved['path'])==saved['sha256']
            assert observed(region['va']+region['size']-0x48,raw[-0x48:],pair['end'],end)
            memory.pmap_regions.append(region);memory.buffers.append(bytearray(raw))
        if plan.get('native_bios_reads'):
            from ps5lab.pmap_lab import BIOS_MAP_RETURNS,native_bios_spec,install_bios_alias
            if insn.mnemonic=='ret' and step['after']['rip'] in BIOS_MAP_RETURNS:
                call=next(s for s in reversed(r['steps'][:index]) if s['rip']==BIOS_MAP_RETURNS[step['after']['rip']])
                saved=r['native_bios_aliases'][bios_index]
                spec=native_bios_spec(memory,call,step['after'],r['native_bios_aliases'][:bios_index])
                for key,value in spec.items():assert saved[key]==value
                raw=Path(saved['path']).read_bytes();assert sha256(saved['path'])==saved['sha256']
                assert not saved['allocation_created_by_host'] and not saved['mapping_added'] and not saved['initialization_supplied']
                prefix=bytes.fromhex(saved['rsp_prefix_hex']);assert raw[:len(prefix)]==prefix
                assert observed(spec['region']['va'],prefix,pair['end'],end)
                install_bios_alias(memory,spec,raw);bios_index+=1
        if plan.get('native_acpi_reads') and insn.address==0xffffffff80a9b20c and not acpi_count:
            from ps5lab.pmap_lab import native_acpi_spec,install_acpi_pool
            saved=r['native_acpi_pool']
            tree=read_json(directory/'qmp.json')[saved['tree_event_index']]['return']
            assert isinstance(tree,str)
            # Early Windows captures used write_text, expanding each LF in
            # QMP's CRLF. Accept only that exact serialization or verbatim UTF-8;
            # regenerate the contract from the original QMP response itself.
            assert Path(saved['tree_path']).read_bytes() in (tree.encode('utf-8'),tree.replace('\n','\r\n').encode('utf-8'))
            spec=native_acpi_spec(memory,step,read_json(Path(plan['ram_profile_directory'])/'ram-report.json'),tree)
            for key,value in spec.items():assert saved[key]==value
            raw=Path(saved['path']).read_bytes()
            assert sha256(saved['path'])==sha256(saved['readback_path'])==saved['sha256']
            assert not saved['allocation_created_by_host'] and not saved['mapping_added'] and not saved['initialization_supplied']
            assert observed(spec['rsdp_va'],bytes.fromhex(spec['rsdp_hex']),pair['end'],end)
            install_acpi_pool(memory,spec,raw);acpi_count+=1
        if plan.get('native_vm_boot_owner'):
            from ps5lab.pmap_lab import vm_boot_return_site,native_vm_boot_spec,install_vm_boot,PHYS_AVAIL
            site=vm_boot_return_site(plan,step['after']['rip'],vm_boot_index) if insn.mnemonic=='ret' else None
            if site:
                call=next(s for s in reversed(r['steps'][:index]) if s['rip']==site)
                saved=r['native_vm_boot_regions'][vm_boot_index]
                tree=read_json(directory/'qmp.json')[saved['tree_event_index']]['return']
                assert Path(saved['tree_path']).read_bytes()==tree.encode()
                spec=native_vm_boot_spec(memory,call,step['after'],r['steps'][:index+1],
                    read_json(Path(plan['ram_profile_directory'])/'ram-report.json'),tree,r['native_vm_boot_regions'][:vm_boot_index])
                for key,value in spec.items():assert saved[key]==value
                raw=Path(saved['path']).read_bytes()
                assert sha256(saved['path'])==sha256(saved['readback_path'])==saved['sha256']
                prefix=bytes.fromhex(saved['rsp_prefix_hex']);assert raw[:len(prefix)]==prefix
                assert observed(spec['region']['va'],prefix,pair['end'],end)
                assert observed(PHYS_AVAIL,bytes.fromhex(spec['phys_avail_hex']),pair['end'],end)
                assert not saved['allocation_created_by_host'] and not saved['mapping_added'] and not saved['initialization_supplied']
                install_vm_boot(memory,spec,raw);vm_boot_index+=1
        complete=not insn.mnemonic.startswith('rep ') or step['after']['rip']==insn.address+insn.size
        assert step['retired']==complete
        retired+=complete;partial+=not complete
        if insn.mnemonic in ('ret','retfq'):returns.append(dict(rip=insn.address,return_rip=step['after']['rip']))
        if insn.mnemonic=='call':
            call_stack.append(dict(entry=step['after']['rip'],return_rip=insn.address+insn.size,call_rip=insn.address))
            if insn.address==0xffffffff80bca010 and step['after']['rip']==0xffffffff80aa3480:pmap=True
        elif insn.mnemonic in ('ret','retfq') and call_stack:
            call=call_stack.pop();assert call['return_rip']==step['after']['rip']
            if frontier or fast:completed_calls.append(dict(call,ret_rip=insn.address))
        if insn.address==FRONTIER:
            assert step['reads']==[dict(address=READ,bytes_hex=memory.read(READ,8).hex())]
            assert step['after']['rax']==int.from_bytes(memory.read(READ,8),'little')
            assert step['after']['rip']==FRONTIER+3 and complete
            assert 'rwatch:ffff80000009b6c4' in pair['stop']
            frontier=dict(instruction_number=retired,value=step['after']['rax'],subsequent_rip=step['after']['rip'])
        if frontier and insn.mnemonic.startswith('j'):
            branches.append(dict(rip=insn.address,next_rip=step['after']['rip']))
    if cr3_pair:
        t=r['native_cr3_transition'];before=r['steps'][-1]['after'];after=r['final_registers']
        assert cr3_pair['mode']=='s' and cr3_pair['before']==t['before']==before and cr3_pair['after']==t['after']==after
        original=instruction(md,memory.loads,data,before['rip']);assert original.bytes.hex()==t['bytes_hex']=='0f22da'
        assert before['rip']==0xffffffff80aa44ac and after['cr3']==before['rdx'] and after['rip']==before['rip']+3
        for key,value in before.items():
            if key not in ('cr3','rip'):assert after[key]==value
        regions=[(x['pa'],bytes(b)) for x,b in zip(memory.pmap_regions,memory.buffers)]
        checked=diagnose(regions,after,40,after['rip'],8,access='execute')
        assert checked==t['required_walks']['next_code'] and not checked['allowed']
        retired+=1
    assert hle_index==len(hle_events)
    assert bios_index==len(r.get('native_bios_aliases',[]))
    assert acpi_count==int(bool(r.get('native_acpi_pool')))
    assert vm_boot_index==len(r.get('native_vm_boot_regions',[]))
    assert retired==r['verified_instruction_count']
    if fault_pair:
        f=r['native_page_fault'];before=r['steps'][-1]['after'];after=r['final_registers']
        assert fault_pair['mode']=='c' and fault_pair['before']==f['before']==before and fault_pair['after']==f['after']==after
        assert f['gate']==interrupt_gate(bytes.fromhex(f['descriptor_hex']),14,system['idt_limit'])
        assert memory.read(f['gate_address'],16).hex()==f['descriptor_hex']
        assert observed(f['gate_address'],bytes.fromhex(f['descriptor_hex']),pairs[-1]['end'],fault_pair['start'])
        assert observed(f['frame_address'],bytes.fromhex(f['stack_before_hex']),pairs[-1]['end'],fault_pair['start'])
        assert memory.read(f['frame_address'],48).hex()==f['stack_before_hex']
        raw=bytes.fromhex(f['frame_hex']);error,rip,cs,flags,rsp,ss=struct.unpack('<6Q',raw)
        assert (error,rip,cs,flags,rsp,ss)==(2,before['rip'],before['cs'],before['eflags']|0x10000,before['rsp'],before['ss'])
        assert after['rip']==f['gate']['target'] and after['cr2']==before['rdi'] and after['rsp']==f['frame_address']
        assert after['eflags']==before['eflags']&~(0x10000|0x100|0x200|0x4000|0x20000)
        for key,value in before.items():
            if key not in ('rip','rsp','cr2','eflags'):assert after[key]==value
        assert observed(f['frame_address'],raw,fault_pair['end'],len(exchanges))
        assert r['fault_writes']==[dict(address=f['frame_address'],bytes_hex=raw.hex())]
        memory.write(f['frame_address'],raw);write_regions.append((f['frame_address'],raw))
    elif not cr3_pair:assert r['final_registers']==r['steps'][-1]['after']
    vmmcall_proof=None
    if r.get('vmmcall_observation'):
        from ps5lab.vmmcall_verify import verify_sony_observation
        def final_observed(at,raw):return observed(at,raw,pairs[-1]['end'],len(exchanges))
        vmmcall_proof=verify_sony_observation(r['vmmcall_observation'],r['final_registers'],memory,r['steps'],final_observed,run)
    if r.get('sony_hv_integration_probe'):
        from ps5lab.experimental_hv.sony_probe import inspect_observation
        assert vmmcall_proof['passed']
        assert r['sony_hv_integration_probe']==inspect_observation(r['vmmcall_observation'])
        assert r['final_registers']==r['sony_hv_integration_probe']['registers']
        assert read_json(directory/'sony-hv-integration.json')==r['sony_hv_integration_probe']
    if r.get('sony_tmr_contract'):
        from ps5lab.experimental_hv.sony_probe import compare_tmr_contract
        assert vmmcall_proof['passed']
        assert r['sony_tmr_contract']==compare_tmr_contract(r['vmmcall_observation'],memory)
        assert read_json(directory/'sony-tmr-contract.json')==r['sony_tmr_contract']
    if r.get('vmmcall_hle'):
        hle=r['vmmcall_hle'];decision=hle['decision']
        hle_cfg=read_json(directory/'vmmcall-hle-profile.json')
        assert hle_cfg['enabled'] is True and hle_cfg['backend']=='authored-svm-guest-only'
        assert hle['observation']==r['vmmcall_observation'] and vmmcall_proof['passed']
        assert hle['calling_function']==0xffffffff80dc24d0
        assert r['final_registers']['rip']==0xffffffff80dc24df and r['final_registers']['rax']==0x14
        assert decision['response']=='unsupported-service' and decision['action']=='retain-real-stop'
        assert decision['return_rax'] is None and decision['native_retirement_credit']==0
        assert not decision['authenticated_service'] and not decision['tmr_mapping_completed'] and not decision['psp_authorization_created']
        assert not hle['original_instruction_attempted'] and not hle['synthetic_response_applied']
        assert not hle['subsequent_dependencies']['actual_continuation_executed']
    prior.verify_segment_snapshots(run,data,h['segment_mapping']['segments'],write_regions)
    if r.get('pmap_final_regions'):
        ad=[]
        for saved,buffer in zip(r['pmap_final_regions'],memory.buffers):
            if getattr(memory,'active_cr3',False):
                from ps5lab.native_cr3_lab import reconcile_ad
                region=next(x for x in memory.pmap_regions if x['pa']==saved['pa'])
                ad.extend(reconcile_ad(memory,region,Path(saved['path']).read_bytes()))
            assert sha256(Path(saved['path']))==hashlib.sha256(buffer).hexdigest()==saved['sha256']
        if getattr(memory,'active_cr3',False):assert ad==r['native_cr3_hardware_ad_changes']
    # Regenerate the baseline tables then apply exactly the explicit laboratory delta.
    initial,mapping=make_tables(h['segment_mapping'],(run/'loader.bin').stat().st_size)
    initial,mapping=add_low_mapping(initial,mapping);initial,mapping=map_ranges(initial,mapping,plan['mappings'])
    base_plan=dict(plan,physical_reservations=[x for x in plan['physical_reservations'] if x!=manifest['reservation']])
    ram=read_json(Path(plan.get('ram_profile_directory',ROOT/'evidence/globe700-sony-msr/profiles'))/'ram-report.json')
    initial,mapping,regen=map_lab(initial,mapping,base_plan,ram['e820'],cfg)
    if h.get('pmap_mapping_laboratory'):
        temporary=(None,run/'loader.bin',initial,mapping,h,c,data)
        rebuilt,_=prepare_pmap(temporary,read_json(directory/'pmap-config.json'),ram,directory,emit=False)
        initial,mapping=rebuilt[2:4]
    assert initial==(run/'tables.bin').read_bytes()
    assert regen['payload_hex']==manifest['payload_hex']==(run/'synthetic-data.bin').read_bytes().hex()
    if r.get('synthetic_backing_before_sha256'):
        for when in ('before','after'):
            assert sha256(directory/f'synthetic-{when}.bin')==manifest['payload_sha256']==r[f'synthetic_backing_{when}_sha256']
    observed_tables=(directory/'observed-tables.bin').read_bytes()
    changes=compare_tables(initial,observed_tables)
    lab_switch=next((s for s in r['steps'] if s['mode']=='native-cr3-kernel-map-lab'),None)
    walk_state=lab_switch['before'] if lab_switch else r['native_cr3_transition']['before'] if cr3_pair else r['final_registers']
    walk=diagnose([(TABLES,observed_tables)],walk_state,40,READ,8)
    assert walk['allowed'] and walk['parts'][0]['walk']['physical_address']==cfg['pa']+(READ-cfg['va'])
    trace=read_bytes(directory/'qemu-trace.log')[r['trace_scope_offset_bytes']:].decode()
    vectors=[int(n,16) for n in re.findall(r'v=([0-9a-f]+) e=',trace)]
    assert vectors==r['kernel_exception_vectors']
    if fault_pair:
        assert vectors==[14]
        assert re.search(r'v=0e e=0002[^\n]*IP=[0-9a-f]+:ffffffff80494174',trace)
    summary=dict(passed=True,independently_verified_retired_original_instructions=retired,
                 debugger_events=len(pairs),partial_rep_events_excluded=partial,frontier=frontier,
                 original_returns=returns,branches_after_frontier=branches,
                 completed_original_calls_after_frontier=completed_calls,entered_native_pmap=pmap,
                 pmap_returned=any(x['entry']==0xffffffff80aa3480 for x in completed_calls),
                 original_elf_sha256=EXPECTED,rx_unchanged=True,rw_changes_explained=True,
                 raw_rsp_pairs_and_memory_replayed=True,independent_captured_walk=walk,
                 hardware_ad_entries_changed=changes,exception_vectors=vectors,
                 native_flag_841bee68=int.from_bytes(memory.read(0xffffffff841bee68,4),'little'),
                 count_scope='One execution only; complete REP counted once; partial REP excluded',
                 synthetic_hardware_assumptions=True,main_initialization_returned=False,sony_userspace=False)
    if fast:
        summary['independently_verified_suffix_instructions']=summary.pop('independently_verified_retired_original_instructions')
        if r.get('instrumented_batch_instructions'):
            summary['instrumented_batch_events']=r['instrumented_batch_instructions']
            summary['mixed_instruction_event_total']=prefix_count+retired+r['instrumented_batch_instructions']
            summary['count_scope']='One run: inferred prefix, RSP suffix and instrumented native batches; not fully independently verified or a retired-instruction count'
        else:
            summary['inferred_total_original_instructions']=prefix_count+retired
            summary['count_scope']='One run: TB-prefix count is inferred and cross-checked; suffix effects independently verified'
    elif r.get('instrumented_batch_instructions'):
        summary['instrumented_batch_events']=r['instrumented_batch_instructions']
        summary['count_scope']='One run: RSP-verified original instructions counted; native batch events excluded. Verification has a captured native-batch gap, not a contiguous instruction replay.'
    if vmmcall_proof:summary['vmmcall_observation']=vmmcall_proof
    if cpuid_events:
        summary['sony_cpuid_hle']=dict(events=len(cpuid_events),policy='measured-qemu-identity-v1',authentic_sony_masks=False,
            native_instruction_credit=0,vmexit_observed=False,native_cpuid_queries=sum('cpuid_personality_queries' in s for s in r['steps']))
    if tmr_events:
        summary['sony_tmr_hle']=dict(events=len(tmr_events),completed_ids=[e['transaction_after']['identifier'] for e in tmr_events if e['transaction_after']['phase']==5],native_instruction_credit=0,vmexit_observed=False)
        for snap in r['tmr_gap_snapshots'].values():assert sha256(snap['path'])==snap['sha256']
    elif plan.get('native_cr3_kernel_map_lab',{}).get('tmr_continuation_pages') is True:
        from ps5lab.native_cr3_lab import physical_regions
        from ps5lab.tmr_pmap_audit import audit_tmr_memory
        summary['tmr_memory']=audit_tmr_memory(r,ram,physical_regions(memory))
    sysinit=[step for step in r['steps'] if step.get('retired') and step['rip']==0xffffffff8074c060]
    assert bool(r.get('sysinit_reached'))==bool(sysinit)
    if sysinit:
        first=sysinit[0]
        assert r['sysinit_entry_event']==dict(rip=first['rip'],before=first['before'],after=first['after'],bytes_hex=first['bytes_hex'])
    summary['sysinit_reached']=bool(sysinit)
    summary['main_initialization_returned']=any(step.get('retired') and step['rip']==0xffffffff80bc9d8c
        and step['mnemonic']=='ret' and step['after']['rip']==0xffffffff804502a4 for step in r['steps'])
    consecutive=longest=0;last_state=None
    for step in r['steps']:
        if step['mode']=='native-pmap-batch':
            consecutive=0;last_state=step['after'];continue
        if step['mode']=='native-cr3-kernel-map-lab':consecutive=0
        if last_state is not None and step['before']!=last_state:consecutive=0
        consecutive+=int(step.get('retired',False));longest=max(longest,consecutive)
        last_state=step['after']
    summary['longest_consecutive_verified_instructions']=longest
    if plan.get('titania_uart_compat'):
        emitted=(run/'titania-uart.log').read_bytes()
        assert emitted==bytes(memory.titania_tx)
        summary['titania_tx_bytes']=len(emitted)
    if elf_bulk:
        summary['native_elf_bulk_writes']=elf_bulk
        write_json(directory/'native-elf-bulk-verification.json',dict(passed=True,writes=elf_bulk))
    summary['native_vm_boot_regions']=vm_boot_index
    if vm_boot_index:
        write_json(directory/'native-vm-boot-verification.json',dict(passed=True,selections=r['native_vm_boot_regions'],
            native_free_cursor_stores=[s for s in r['steps'] if s.get('retired') and s['rip']==0xffffffff80d3467e]))
    summary['independent_verifier_sha256']=VERIFIER_SHA256
    if free_model is not None:summary['native_freepages_replay_model_sha256']=free_model_sha256
    write_json(directory/'independent-verification.json',summary)
    return summary


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('directory',type=Path);args=p.parse_args()
    proof=verify_capture(args.directory)
    print(json.dumps({k:v for k,v in proof.items() if k in ('passed','independently_verified_retired_original_instructions','frontier','native_flag_841bee68')}))
