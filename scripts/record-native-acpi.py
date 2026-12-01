"""Package a replay-passed native ACPI run without copying original ELF RAM."""
import argparse
import importlib.util
from datetime import datetime,timezone
import json
from pathlib import Path
import shutil
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.paging_harness import diagnose
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL
from ps5lab.globe_handoff_probe import decoder,instruction


def main():
    p=argparse.ArgumentParser();p.add_argument('capture',type=Path);p.add_argument('--output',type=Path,required=True)
    args=p.parse_args();capture=args.capture.resolve();out=args.output.resolve()
    proof=json.loads((capture/'independent-verification.json').read_text())
    assert proof['passed']
    module_spec=importlib.util.spec_from_file_location('batch_qmp_audit',ROOT/'scripts/verify-mpbs-lab.py')
    audit=importlib.util.module_from_spec(module_spec);module_spec.loader.exec_module(audit)
    r=audit.read_json(capture/'report.json',share_registers=True);run=Path(r['run_dir'])
    assert not r.get('observer_error') and r['original_unchanged'] and r['qemu_unchanged']
    out.mkdir(parents=True,exist_ok=True);archive=out/'verified-run';archive.mkdir(exist_ok=True)
    files={}
    for directory in (capture,run):
        for source in directory.iterdir():
            name=source.name
            if not source.is_file():continue
            include=(name in ('config.json','reproducibility.json','source-snapshot.json.gz','summary.json',
                     'independent-verification.json','native-elf-bulk-verification.json','native-vm-boot-verification.json','launch.json','qemu-trace.log','sony-cpuid-hle.json',
                     'sony-tmr-hle.json','titania-uart.log','native-acpi-memory-tree.txt','native-acpi-memory-regions.txt')
                     or name in ('report.json.gz','gdb-transcript.json.gz','qmp.json.gz')
                     or name.startswith('vm-free-pages-model-rejection-') and name.endswith('.json')
                     or name.startswith(('native-bios-','native-acpi-pool-','native-vm-boot-')) and name.endswith('.bin')
                     or name.startswith('native-vm-boot-') and name.endswith('-tree.txt'))
            if include:
                target=archive/name;shutil.copyfile(source,target)
                files[name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
    pool=r['native_acpi_pool'];raw=Path(pool['path']).read_bytes();pa=pool['region']['pa']
    assert sha256(pool['path'])==sha256(pool['readback_path'])==pool['sha256']
    def table(address):
        off=address-pa
        if not 0<=off<=len(raw)-36:return dict(pa=address,captured=False)
        header=raw[off:off+36];length=int.from_bytes(header[4:8],'little')
        complete=36<=length<=len(raw)-off
        return dict(pa=address,captured=True,signature=header[:4].decode('ascii',errors='replace'),
                    length=length,header_hex=header.hex(),complete=complete,
                    checksum_mod256=sum(raw[off:off+length])%256 if complete else None)
    root=table(pool['root_pa']);children=[]
    if root.get('complete') and root['signature']=='RSDT':
        off=pool['root_pa']-pa
        for start in range(off+36,off+root['length'],4):children.append(table(int.from_bytes(raw[start:start+4],'little')))
    callbacks=[];pending=[]
    for n,s in enumerate(r['steps']):
        if not s.get('retired'):continue
        if s['rip']==0xffffffff8074c1a0 and s['mnemonic']=='call':
            row=dict(entry=s['after']['rip'],call=s,index=n,returned=False)
            callbacks.append(row);pending.append((s['rip']+len(bytes.fromhex(s['bytes_hex'])),row))
        if s['mnemonic']=='ret' and pending and s['after']['rip']==pending[-1][0]:
            _,row=pending.pop();row.update(returned=True,return_event=s,return_index=n)
    blocked=next((s for s in r['steps'] if s['rip']==0xffffffff80a9a4b0 and s.get('retired')
                  and any(x['address']==0xffffffff88c0e2c5 for x in s['reads'])),None)
    assert blocked is not None
    write_json(out/'verified-acpi-reads.json',dict(pool=pool,root=root,children=children,
        formerly_blocked_instruction=blocked,callbacks=callbacks,
        root_pointer_read=next(s for s in r['steps'] if s['rip']==0xffffffff80a9b20c)))
    blsr=[s for s in r['steps'] if s.get('retired') and s['mnemonic']=='blsr']
    if blsr:write_json(out/'verified-native-blsr.json',dict(passed=True,events=blsr))
    uma=[];uma_counts={};md=decoder()
    for step in r['steps']:
        if not step.get('retired') or step['mnemonic'] not in ('div','idiv','popcnt','pdep','bsf'):continue
        decoded=next(md.disasm(bytes.fromhex(step['bytes_hex']),step['rip'],count=1))
        kind=decoded.mnemonic+str(decoded.operands[0].size*8)
        uma_counts[kind]=uma_counts.get(kind,0)+1;uma.append(step)
    if uma:
        write_json(out/'verified-native-uma-integer.json',dict(passed=True,
            independent_proof_sha256=sha256(capture/'independent-verification.json'),
            counts=uma_counts,events=uma))
    page_loop=[s for s in r['steps'] if s.get('retired') and 0xffffffff80d346f0<=s['rip']<0xffffffff80d34710]
    page_batches=[s for s in r['steps'] if s.get('scan_semantics',{}).get('kind')=='vm-page-initialization']
    if page_loop or page_batches:
        for batch in page_batches:
            for image in batch['pmap_before']+batch['pmap_after']:
                if any(x['region']['pa']==image['pa'] and x['region']['va']==batch['after']['rcx']
                       for x in r.get('native_vm_boot_regions',[])):
                    source=Path(image['path']);target=archive/source.name;shutil.copyfile(source,target)
                    files[source.name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
        write_json(out/'verified-native-vm-page-initialization.json',dict(passed=True,
            scalar_verified_instructions=len(page_loop),scalar_verified_field_stores=sum(s['rip']==0xffffffff80d34706 for s in page_loop),
            first_scalar_steps=page_loop[:8],last_scalar_steps=page_loop[-8:],
            instrumented_batches=page_batches,
            instrumented_events=sum(s['instrumented_instruction_events'] for s in page_batches)))
    batches=[s for s in r['steps'] if s['mode']=='native-pmap-batch']
    if batches:
        receipts=[audit.batch_count_receipts(capture/'qmp.json',s['icount_before'],s['icount_after']) for s in batches]
        assert sum(x['events'] for x in receipts)==r['instrumented_batch_instructions']
        write_json(out/'verified-native-batch-qmp-counts.json',dict(passed=True,receipts=receipts,
            accelerated_native_events=sum(x['events'] for x in receipts),
            independent_proof_sha256=sha256(capture/'independent-verification.json'),qmp_archive_sha256=sha256(archive/'qmp.json.gz')))
    free_batches=[s for s in batches if s.get('scan_semantics',{}).get('kind')=='vm-free-pages']
    if free_batches:
        for source,expected in ((ROOT/'ps5lab/pmap_batch.py',proof['native_freepages_replay_model_sha256']),
                                (ROOT/'scripts/verify-mpbs-lab.py',proof['independent_verifier_sha256'])):
            assert sha256(source)==expected
            target=archive/('replay-'+source.name);shutil.copyfile(source,target)
            files[target.name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
        for batch in free_batches:
            for kind in ('before','after'):
                source=Path(batch['stack_snapshot'][kind]);target=archive/source.name;shutil.copyfile(source,target)
                files[source.name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
            for image in batch['pmap_before']+batch['pmap_after']:
                if any(x['region']['pa']==image['pa'] for x in r.get('native_vm_boot_regions',[])):
                    source=Path(image['path']);target=archive/source.name;shutil.copyfile(source,target)
                    files[source.name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
        write_json(out/'verified-native-free-pages.json',dict(passed=True,batches=free_batches,
            native_range_iterations=sum((s['after']['rbx']-s['before']['rbx'])//0x4000 for s in free_batches),
            instrumented_events=sum(s['instrumented_instruction_events'] for s in free_batches),
            independent_proof_sha256=sha256(capture/'independent-verification.json')))
    vm_rep=[s for s in r['steps'] if s.get('retired') and s['mode']=='owned-rep-qmp-snapshot'
            and any(x['region']['pa']<=s['bulk_write']['physical']
                    and s['bulk_write']['physical']+s['bulk_write']['size']<=x['region']['pa']+x['region']['size']
                    for x in r.get('native_vm_boot_regions',[]))]
    if vm_rep:
        for step in vm_rep:
            for kind in ('before','after'):
                source=Path(step['snapshots'][kind]);target=archive/source.name;shutil.copyfile(source,target)
                files[source.name]=dict(bytes=target.stat().st_size,sha256=sha256(target))
        write_json(out/'verified-native-vm-rep.json',dict(passed=True,events=vm_rep))
    last=next(s for s in reversed(r['steps']) if s.get('retired') and s['mode']!='native-pmap-batch')
    completed=any(s.get('retired') and s['mnemonic']=='ret' and s['after']['rip']==0xffffffff804502ac for s in r['steps'])
    state=r['final_registers'];dependency=r.get('dependency');walk=None;computed_operand=None
    if dependency:
        loads=[s for s in inspect_elf64(KERNEL)['program_headers'] if s['type']==1]
        next_insn=instruction(decoder(),loads,KERNEL.read_bytes(),state['rip'])
        if 'address' not in dependency and next_insn.mnemonic=='rep stosq':
            computed_operand=dict(address=state['rdi'],size=state['rcx']*8,write=True,instruction_retired=False)
        elif 'address' not in dependency:
            from ps5lab.x86_effects import predict,Dependency
            class FirstOperand(Exception):pass
            def first_read(address,size):raise FirstOperand(address,size)
            try:predict(next_insn,state,first_read)
            except FirstOperand as operand:
                computed_operand=dict(address=operand.args[0],size=operand.args[1],write=False,instruction_retired=False)
            except Dependency:pass
    access=dependency if dependency and 'address' in dependency else computed_operand
    if access:
        regions=[(x['pa'],Path(x['path']).read_bytes()) for x in r['pmap_final_regions']]
        walk=diagnose(regions,state,40,access['address'],access.get('size',1),
                      access='write' if access.get('write') or next_insn.mnemonic.startswith('rep stos') else 'read',supervisor_only=True)
    result=dict(source_directory=str(capture),run_directory=str(run),passed=True,stop_reason=r['stop_reason'],
        verified_suffix_instructions=proof.get('independently_verified_suffix_instructions',proof.get('independently_verified_retired_original_instructions')),
        longest_consecutive_verified_instructions=proof['longest_consecutive_verified_instructions'],
        inferred_prefix_instructions=r.get('fast_prefix',{}).get('retired_original_prefix',0),
        accelerated_native_events=r.get('instrumented_batch_instructions',0),
        hle_interventions=len(r.get('sony_tmr_hle_events',[]))+len(r.get('sony_cpuid_hle_events',[])),
        verified_elf_bulk_writes=len(proof.get('native_elf_bulk_writes',[])),
        verified_native_blsr=len(blsr),native_vm_boot_regions=proof.get('native_vm_boot_regions',0),
        verified_native_uma_integer=uma_counts,
        verified_native_vm_rep=len(vm_rep),
        sysinit_reached=proof['sysinit_reached'],sysinit_completed=completed,
        callbacks_called=len(callbacks),callbacks_returned=sum(x['returned'] for x in callbacks),
        last_retired=last,next_instruction=state,dependency=dependency,computed_next_operand=computed_operand,dependency_walk=walk,
        kernel_exception_vectors=r['kernel_exception_vectors'],uart_bytes=(run/'titania-uart.log').stat().st_size,
        qemu_sha256=r['qemu_sha256'],original_unchanged=True,qemu_unchanged=True,
        observer_wall_seconds=r['observer_wall_seconds'],archive_files=files)
    free_scalar=[s for s in r['steps'] if s.get('retired') and s['rip']==0xffffffff80d34a3a]
    if free_scalar or free_batches:
        result['native_vm_freepage_progress']=dict(page_bytes=0x4000,
            completed_scalar_loop_iterations=len(free_scalar),
            completed_batch_loop_iterations=sum((s['after']['rbx']-s['before']['rbx'])//0x4000 for s in free_batches))
        if free_scalar:
            last_free=free_scalar[-1]
            result['native_vm_freepage_progress'].update(last_completed_scalar_physical=last_free['before']['rbx'],
                next_scalar_physical_cursor=last_free['after']['rbx'],phys_avail_slot=last_free['before']['r14'])
    array=next((x for x in r.get('native_vm_boot_regions',[]) if x['call_rip']==0xffffffff80d345f5),None)
    if array:
        from ps5lab.pmap_batch import audit_free_page_tables
        images=r['pmap_final_regions'];regions=[(x['pa'],Path(x['path']).read_bytes()) for x in images]
        image=next(x for x in images if x['pa']==array['region']['pa'])
        audit=audit_free_page_tables(regions,state,Path(image['path']).read_bytes(),array['requested_size']//0x78)
        audit['independent_proof_sha256']=sha256(capture/'independent-verification.json')
        write_json(out/'verified-native-vm-ownership.json',audit)
        result['architectural_ownership_consistent']=audit['architectural_ownership_consistent']
    if r['handoff']['plan'].get('native_cr3_arena_reservation'):
        from ps5lab.globe_preload import validate_native_cr3_reservation
        write_json(out/'verified-native-cr3-efi-reservation.json',validate_native_cr3_reservation(r['handoff']['plan'],
            (run/'preload_path.bin').read_bytes()[:r['handoff']['plan']['preload_bytes']]))
    write_json(out/'result.json',result)
    previous=json.loads((out/'preservation-before.json').read_text())
    assert all(sha256(path)==value for path,value in previous['preserved_hashes'].items())
    write_json(out/'preservation-after.json',dict(checked_at=datetime.now(timezone.utc).isoformat(),
               all_hashes_match=True,preserved_hashes=previous['preserved_hashes']))
    print(json.dumps({k:result[k] for k in ('verified_suffix_instructions','accelerated_native_events','callbacks_called','callbacks_returned','sysinit_completed','uart_bytes')}))


if __name__=='__main__':main()
