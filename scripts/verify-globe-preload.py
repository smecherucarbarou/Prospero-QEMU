"""Recompute the preload milestone from raw RSP and QEMU memory snapshots.

Read-only/offline; never launches QEMU or rewrites any Sony artifact.
"""
import gzip
import bisect
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,make_tables,walk,NX
from ps5lab.globe_handoff import add_low_mapping
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.globe_preload import map_ranges,prepare_preload
from ps5lab.globe_preload_probe import system_context,PreloadMemory
from ps5lab.elf_contract import inspect_elf64
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.x86_effects import verify,Dependency
from importlib.util import spec_from_file_location,module_from_spec
from ps5lab.efi_guest_map import parse_e820
from ps5lab.kernel_launch import kernel_cpu_argument

spec=spec_from_file_location('prior_handoff_verifier',ROOT/'scripts/verify-globe-handoff.py')
prior=module_from_spec(spec);spec.loader.exec_module(prior);decode_registers=prior.decode_registers
OUT=ROOT/'evidence/globe700-preload'


def read_json(path):
    if path.exists():return json.loads(path.read_text())
    return json.loads(gzip.decompress(path.with_suffix(path.suffix+'.gz').read_bytes()))


def verify_segment_snapshots(run,data,segments,write_regions):
    """Reject RX mutations and any file-backed change without a verified write."""
    for s in segments:
        expected=bytearray(data[s['source_offset']:s['source_offset']+s['file_bytes']])
        assert sha256(run/f"before-{s['index']}.bin")==s['source_sha256']
        for at,raw in write_regions:
            start=max(at,s['link_vaddr']);end=min(at+len(raw),s['link_vaddr']+s['file_bytes'])
            if start<end:
                assert 'W' in s['permissions']
                expected[start-s['link_vaddr']:end-s['link_vaddr']]=raw[start-at:end-at]
        assert sha256(run/f"after-{s['index']}.bin")==hashlib.sha256(expected).hexdigest()


def verify_capture_memory(directory,r,c,data,write_regions,*,profiles=OUT):
    """Common final integrity checks, including synthetic Sony experiments."""
    run=Path(r['run_dir']);h=r['handoff'];plan=h['plan']
    verify_segment_snapshots(run,data,plan['segment_mapping']['segments'],write_regions)
    tables,mapping=make_tables(h['segment_mapping'],(run/'loader.bin').stat().st_size)
    tables,mapping=add_low_mapping(tables,mapping);tables,mapping=map_ranges(tables,mapping,plan['mappings'])
    assert (run/'tables.bin').read_bytes()==tables
    observed=(directory/'observed-tables.bin').read_bytes()
    for va,m in mapping.items():
        got=walk(observed,va);entry=got['steps'][-1]['entry']
        assert got['physical']==m['pa'] and bool(entry&2)==m['writable'] and bool(entry&NX)==(not m['executable'])
    for va in range(plan['quarantine_va_start'],plan['quarantine_va_end'],4096):assert not walk(observed,va)['present']
    assert not walk(observed,plan['old_unmapped_module_va'])['present']
    profile=read_json(profiles/'ram-report.json')
    reconstructed,payload=prepare_preload(c,data,profile,(profiles/'ram-memory-tree.txt').read_text())
    assert reconstructed==plan and (run/'preload_path.bin').read_bytes()==payload+bytes(4096-len(payload))
    assert sha256(run/'live-e820.bin')==profile['e820_sha256'] and r['live_e820_matches_profile']
    assert any(a==plan['module_va']+48 and int.from_bytes(raw,'little')==0xffffffff80210000 for a,raw in write_regions)
    launch_text=json.dumps(read_json(directory/'launch.json'))
    assert 'tcg,thread=single,one-insn-per-tb=on' in launch_text and 'ps5lab-strict-msr=on' in launch_text
    assert '"-nic", "none"' in launch_text and '"-m", "512"' in launch_text
    assert not any(flag in launch_text for flag in ('"-drive"','"-hda"','"-blockdev"','"-netdev"'))
    return dict(page_mapping_permissions_verified=len(mapping),unresolved_rela_quarantine_unmapped=True,
        live_e820_revalidated_before_sony_entry=True,original_rx_snapshots_unchanged=True,
        original_rw_snapshot_changes_explained_by_verified_native_writes=True,
        native_preload_address_conversion_verified=True,launch_isolation_verified=True)


def verify_profiles():
    ram=read_json(OUT/'ram-report.json');raw=(OUT/'ram-e820.bin').read_bytes()
    assert hashlib.sha256(raw).hexdigest()==ram['e820_sha256'] and parse_e820(raw)==ram['e820']
    assert ram['memory_size_summary']=={'base-memory':512<<20,'plugged-memory':0}
    previous=None
    for prefix,count in (('cpuid',1152),('cpuid-hypervisor',1184)):
        profile=read_json(OUT/(prefix+'-profile.json'));raw=(OUT/(prefix+'-cpuid.bin')).read_bytes()
        assert hashlib.sha256(raw).hexdigest()==profile['buffer_sha256']
        assert struct.unpack_from('<II',raw)==(0x43505549,count) and len(raw)==16+count*24
        rows=[dict(zip(('leaf','subleaf','eax','ebx','ecx','edx'),struct.unpack_from('<6I',raw,at))) for at in range(16,len(raw),24)]
        assert rows==profile['rows'] and profile['qemu_sha256']==ram['qemu_sha256']
        assert profile['cpu_argument']==kernel_cpu_argument() and profile['qemu_exit_code']==0
        assert profile['cpu_count']==1 and profile['sony_instructions_executed']==0 and not profile['sony_bytes_loaded']
        assert profile['measured_state']==dict(cr0=0x80010033,cr4=0x20,efer=0xd00)
        assert sha256(Path(profile['run_dir'])/'loader.bin')==profile['loader_sha256']
        lookup={(r['leaf'],r['subleaf']):r for r in rows};assert len(lookup)==count
        if previous:assert all(lookup[k]==v for k,v in previous.items())
        previous=lookup
    return dict(e820_raw_bytes_match_profile=True,measured_cpuid_records=1184,
                baseline_1152_cpuid_records_unchanged=True,sony_executed_by_profile_guests=False)


def verify_capture(directory,partial=False,*,native_fault=False,previous_frontier=215,handler=False,legacy_lbr=False,
                   synthetic_sony=False,cpu_profile=None):
    r=read_json(directory/'report.json');run=Path(r['run_dir']);h=r['handoff'];plan=h['plan']
    c=inspect_elf64(KERNEL);data=KERNEL.read_bytes();loads=[s for s in c['program_headers'] if s['type']==1];md=decoder()
    transcript=read_json(directory/'gdb-transcript.json')
    # Normalize request/reply pairs, rejecting omitted or unsolicited packets.
    if len(transcript)%2:
        assert partial and set(transcript[-1])=={'send'}
        transcript=transcript[:-1]
    exchanges=[]
    for request,response in zip(transcript[::2],transcript[1::2]):
        assert set(request)=={'send'} and set(response)=={'receive'}
        exchanges.append((request['send'],response['receive']))
    commands=[a for a,b in exchanges]
    assert not any(a.startswith(('M','X','P','G','Z0')) or a=='D' for a in commands)
    architectural=[];memory_reads=defaultdict(list);last=None;pending=None
    for index,(command,reply) in enumerate(exchanges):
        if command in ('s','c'):
            assert reply.startswith(('T05','S05'))
            pending=(command,last,index)
        elif command=='g':
            state=decode_registers(reply)
            if pending is not None:
                mode,before,at=pending
                architectural.append(dict(mode=mode,before=before,after=state,start=at,end=index))
                pending=None
            last=state
        elif command.startswith('m'):
            address,size=(int(x,16) for x in command[1:].split(','))
            raw=bytes.fromhex(reply);assert len(raw)==size
            memory_reads[(address,raw)].append(index)
    def observed_read(address,raw,start,end):
        positions=memory_reads[(address,raw)];at=bisect.bisect_right(positions,start)
        return at<len(positions) and positions[at]<end
    # First two continues are BIOS -> own loader and own loader -> Sony entry.
    pairs=architectural[2:]
    assert architectural[0]['after']['rip']==h['loader_start']
    assert architectural[1]['after']==r['entry_registers']
    assert len(pairs)>=len(r['steps'])
    # The timed-out first capture can end in a request without a reply.
    if not partial:
        expected_pairs=len(r['steps'])+int(native_fault)+(len(r['handler_steps'])+1 if handler else 0)
        if legacy_lbr:expected_pairs+=len(r['nested_handler_steps'])+1
        assert len(pairs)==expected_pairs and pending is None
    system=system_context(cpu_profile);retired=0;partial_rep=0;bulk=0
    if synthetic_sony:
        assert not native_fault and not handler and not legacy_lbr
        system.update(_sony_msr_experiment=True,_sony_shadow={n:0 for n in range(0xc000010f,0xc0000118)})
    memory=PreloadMemory(c,data,h['words'],plan,(run/'preload_path.bin').read_bytes()[:plan['preload_bytes']])
    initialized={};write_regions=[];returns=[]
    for index,(step,pair) in enumerate(zip(r['steps'],pairs)):
        assert pair['before']==step['before'] and pair['after']==step['after']
        if index:assert r['steps'][index-1]['after']==step['before']
        i=instruction(md,loads,data,step['rip']);assert i.bytes.hex()==step['bytes_hex']
        assert pair['mode']==('c' if step['mode']=='rep-to-end-hardware-breakpoint' else 's')
        reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
        def cached(at,n):
            for (base,size),raw in reads.items():
                if base<=at and at+n<=base+size:return raw[at-base:at-base+n]
            raise AssertionError(('Missing recorded read',hex(at),n))
        start=architectural[1]['end'] if index==0 else pairs[index-1]['end']
        for (address,size),raw in reads.items():
            memory.check(address,size)
            assert observed_read(address,raw,start,pair['start'])
        for w in step['writes_after']:
            at=w['address'];raw=bytes.fromhex(w['bytes_hex']);memory.check(at,len(raw),True)
            end=pairs[index+1]['start'] if index+1<len(pairs) else len(exchanges)
            assert observed_read(at,raw,pair['end'],end)
        effect=verify(i,step['before'],step['after'],cached,step['writes_after'],system_state=system)
        assert effect.get('system_effects',[])==step.get('system_effects',[])
        for change in effect.get('system_effects',[]):
            if change['kind'] in ('gdt','idt'):
                match=re.search(change['kind'].upper()+r'=\s*([0-9a-f]+)\s+([0-9a-f]+)',step['system_hmp_after'],re.I)
                assert match and (int(match[1],16),int(match[2],16))==(change['base'],change['limit'])
                system[change['kind']+'_base']=change['base'];system[change['kind']+'_limit']=change['limit']
            elif change['kind'] in ('synthetic-sony-msr','architectural-msr'):
                msr=change['msr']
                label=('PS5LAB_SYNTHETIC_SONY_'+('CONTROL' if msr==0xc000010f else 'BANK'+str(msr-0xc0000110))
                       if change['kind']=='synthetic-sony-msr' else f'PS5LAB_ARCH_MSR_{msr:x}')
                match=re.search(label+r'=([0-9a-f]{16})',step['system_hmp_after'],re.I)
                assert match and int(match[1],16)==change['value']
                system.setdefault('_sony_shadow' if change['kind']=='synthetic-sony-msr' else '_architectural_msr',{})[msr]=change['value']
            elif change['kind']=='tr':
                match=re.search(r'TR\s*=\s*([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)',step['system_hmp_after'],re.I)
                assert match and tuple(int(v,16) for v in match.groups())==(change['selector'],change['base'],change['limit'])
        complete=not i.mnemonic.startswith('rep ') or step['after']['rip']==i.address+i.size
        assert step['retired']==complete;retired+=complete;partial_rep+=not complete
        bulk+=pair['mode']=='c'
        if i.mnemonic=='ret':returns.append((i.address,step['after']['rip']))
        for w in step['writes_after']:
            at=w['address'];raw=bytes.fromhex(w['bytes_hex']);memory.write(at,raw)
            write_regions.append((at,raw))
            for j,b in enumerate(raw):initialized[at+j]=b
    assert retired==r['verified_instruction_count'] and r['new_frontier_instruction_count']==retired-previous_frontier
    if not synthetic_sony:assert partial_rep==8
    assert (r['native_msr_fault']['before'] if native_fault else r['final_registers'])==r['steps'][-1]['after']
    result=dict(retired_original_instructions=retired,debugger_step_events=len(r['steps']),
        distinct_original_rips=len({s['rip'] for s in r['steps']}),partial_rep_events_excluded=partial_rep,
        whole_rep_instructions_completed_by_hardware_breakpoint=bulk,all_rsp_register_pairs_match=True,
        all_recorded_reads_and_writes_match_raw_rsp=True,original_opcodes_and_defined_flags_verified=True)
    assert r['original_unchanged'] and r['qemu_unchanged']
    raw_trace=(directory/'qemu-trace.log').read_bytes()
    scope=r['trace_scope_offset_bytes'];assert 0<=scope<=len(raw_trace)
    actual_vectors=[int(x,16) for x in re.findall(r'v=([0-9a-f]+) e=',raw_trace[scope:].decode(errors='replace'))]
    assert actual_vectors==r['kernel_exception_vectors']
    result['exception_vectors_reparsed_from_raw_qemu_trace']=True
    assert r['kernel_exception_vectors']==([13,13,13] if legacy_lbr else ([13,13] if handler else ([13] if native_fault else [])))
    if partial:
        assert r['timeout_reached'];result['observer_timeout_not_kernel_fault']=True
        return result
    assert not r.get('observer_error') and not r['timeout_reached'] and not r['trace_limit_reached']
    assert r['stop_reason']==('verified-private-msr-recursion-before-third-handler-entry' if legacy_lbr else ('verified-nested-gp-before-handler-reentry' if handler else ('verified-native-gp-before-handler' if native_fault else 'stopped-before-unexplained-dependency')))
    assert r['qemu_exit_code']==0
    if synthetic_sony:
        assert r['kernel_exception_vectors']==[]
        target=[s for s in r['steps'] if s['rip']==0xffffffff80a19e0f]
        assert len(target)==1 and target[0]['bytes_hex']=='0f30' and target[0]['retired']
        assert target[0]['before']['rcx']==0xc000010f and target[0]['before']['rax']==1 and target[0]['before']['rdx']==0
        assert target[0]['after']['rip']==0xffffffff80a19e11
        result.update(synthetic_hardware_assumptions=True,strict_evidence=False,sony_shadow=system['_sony_shadow'],
                      verified_returns=returns,private_wrmsr_retired=True,native_faults_observed=0)
        result.update(verify_capture_memory(directory,r,c,data,write_regions,profiles=directory.parent/'profiles'))
        return result
    assert r['dependency']==dict(rip=0xffffffff80a19e0f,reason='unmodeled-msr-contract',msr=0xc000010f,mnemonic='wrmsr')
    initial_frontier=r['native_msr_fault']['before'] if native_fault else r['final_registers']
    assert initial_frontier['rax']==1 and initial_frontier['rdx']==0
    assert initial_frontier['gs_base']==0xffffffff84480b80 and initial_frontier['cr4']==0x620
    assert not r['first_init_function_completed'] and not r['full_kernel_initialization'] and not r['sony_userspace']
    # Completed calls/returns, not labels inferred only from the final RIP.
    expected_returns={0xffffffff80bc72d0,0xffffffff80bc910f,0xffffffff80bc9118,
                      0xffffffff80bc9399,0xffffffff80bc93c5,0xffffffff80bc9b33}
    assert expected_returns<={ret for at,ret in returns}
    assert any(s['rip']==0xffffffff80bc9b33 and s['after']['rip']==0xffffffff80a19c30 for s in r['steps'])
    if native_fault:
        from ps5lab.debugextn import interrupt_gate,validate_gp_frame
        f=r['native_msr_fault'];pair=pairs[len(r['steps'])];last=pairs[len(r['steps'])-1]['end']
        assert pair['mode']=='c' and pair['before']==f['before'] and pair['after']==f['after']
        if not handler:assert pair['after']==r['final_registers']
        descriptor=bytes.fromhex(f['gate']['raw_hex']);frame=bytes.fromhex(f['frame_hex'])
        assert observed_read(f['gate_address'],descriptor,last,pair['start'])
        assert memory.read(f['gate_address'],16)==descriptor
        assert interrupt_gate(descriptor,13,system['idt_limit'])==f['gate']
        native=instruction(md,loads,data,f['gate']['target'])
        assert native.bytes[:1].hex()==f['original_handler_first_byte']
        assert observed_read(f['frame_address'],bytes.fromhex(f['stack_before_hex']),last,pair['start'])
        assert memory.read(f['frame_address'],48).hex()==f['stack_before_hex']
        assert observed_read(f['frame_address'],frame,pair['end'],len(exchanges))
        assert validate_gp_frame(f['before'],f['after'],frame,f['gate'])==f['verified']
        if not handler:assert r['fault_writes']==[dict(address=f['frame_address'],bytes_hex=frame.hex())]
        write_regions.append((f['frame_address'],frame))
        memory.write(f['frame_address'],frame)
        trace=(directory/'qemu-trace.log').read_text()
        frames=re.findall(r'v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)',trace[r['trace_scope_offset_bytes']:])
        expected_frames=[(0,f['before']['rip'])]+([(0,r['nested_handler_fault']['before']['rip'])] if handler else [])
        if legacy_lbr:expected_frames.append((0,r['recursive_handler_fault']['before']['rip']))
        assert [(int(e,16),int(ip,16)) for e,ip in frames]==expected_frames
        result.update(faulting_msr_attempts=1,faulting_msr_retired=False,actual_wrmsr_success=False,
            native_gp_handler_entry=f['gate']['target'],handler_instructions_executed=0,
            architectural_gp_frame_matches_raw_rsp=True,frame_matches_qemu_exception_trace=True)
        if legacy_lbr:
            from ps5lab.globe_lbr_probe import RESET_BANK,PRIVATE_READ
            from ps5lab.globe_handler_probe import validate_partial_frame
            system['_legacy_lbr']=dict(RESET_BANK)
            cursor=len(r['steps'])+1;origin=f;diagnostics=[]
            for entry in range(2):
                field='handler' if entry==0 else 'nested_handler'
                hs=r[field+'_steps'];hp=pairs[cursor:cursor+len(hs)]
                assert len(hs)==len(hp)==r[field+'_verified_instruction_count']==18
                previous=pairs[cursor-1]['end']
                for index,(step,pair) in enumerate(zip(hs,hp)):
                    assert pair['mode']=='s' and pair['before']==step['before'] and pair['after']==step['after']
                    assert step['before']==(hs[index-1]['after'] if index else origin['after'])
                    i=instruction(md,loads,data,step['rip']);assert i.bytes.hex()==step['bytes_hex']
                    begin=hp[index-1]['end'] if index else previous
                    reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
                    for (at,n),raw in reads.items():assert observed_read(at,raw,begin,pair['start'])
                    verify(i,step['before'],step['after'],lambda at,n:reads[(at,n)],step['writes_after'],system_state=system)
                    for w in step['writes_after']:
                        at=w['address'];raw=bytes.fromhex(w['bytes_hex']);end=pairs[cursor+index+1]['start']
                        assert observed_read(at,raw,pair['end'],end)
                        memory.write(at,raw);write_regions.append((at,raw))
                    assert step['retired'] and i.mnemonic not in ('iretq','call','ret')
                    if i.mnemonic=='rdmsr':
                        assert step['before']['rcx'] in (0x1dd,0x1de)
                        assert step['after']['rax']==step['after']['rdx']==0
                        diagnostics.append(dict(entry=entry,msr=step['before']['rcx'],value=0,rip=i.address))
                cursor+=len(hs);pair=pairs[cursor]
                n=r['nested_handler_fault' if entry==0 else 'recursive_handler_fault']
                assert pair['mode']=='c' and pair['before']==n['before']==hs[-1]['after'] and pair['after']==n['after']
                assert n['before']['rip']==PRIVATE_READ and n['before']['rcx']==0xc0000110
                partial=r['handler_partial_frames'][entry];at=partial['address'];raw=bytes.fromhex(partial['bytes_hex'])
                assert at==origin['frame_address']-0xe0 and observed_read(at,raw,hp[-1]['end'],pair['start'])
                assert memory.read(at,len(raw))==raw and raw[0x90:0xa0]==bytes(16)
                assert validate_partial_frame(origin,raw)==partial['verified']
                raw=bytes.fromhex(n['frame_hex']);descriptor=bytes.fromhex(n['gate']['raw_hex'])
                assert n['gate']==f['gate'] and observed_read(n['gate_address'],descriptor,hp[-1]['end'],pair['start'])
                assert observed_read(n['frame_address'],bytes.fromhex(n['stack_before_hex']),hp[-1]['end'],pair['start'])
                assert memory.read(n['frame_address'],48).hex()==n['stack_before_hex']
                assert observed_read(n['frame_address'],raw,pair['end'],len(exchanges))
                assert validate_gp_frame(n['before'],n['after'],raw,n['gate'])==n['verified']
                memory.write(n['frame_address'],raw);write_regions.append((n['frame_address'],raw))
                cursor+=1;origin=n
            assert cursor==len(pairs) and pairs[-1]['after']==r['final_registers']
            assert r['fault_writes']==[dict(address=x['frame_address'],bytes_hex=x['frame_hex'])
                for x in (f,r['nested_handler_fault'],r['recursive_handler_fault'])]
            assert r['initial_cpu_frame_final_hex']==f['frame_hex']==memory.read(f['frame_address'],48).hex()
            assert not any(s['mnemonic']=='wrmsr' and (s['before']['rcx']&0xffffffff)==0x1d9 for s in r['steps'])
            assert len(diagnostics)==4
            result.update(handler_instructions_executed=18,nested_handler_instructions_executed=18,
                handler_total_retired=36,additional_beyond_historical_8=28,diagnostic_reads=diagnostics,
                native_handler_entries=2,third_handler_entry_instructions_executed=0,
                initial_exception_frame_unmodified=True,all_three_gp_frames_match_raw_rsp=True,
                wrmsr_retried=False,wrmsr_skipped=False,iretq_executed=False,panic_observed=False,
                debugger_entry_observed=False,classification='Recursive GP on private diagnostic MSR C0000110')
        elif handler:
            from ps5lab.globe_handler_probe import validate_partial_frame
            hs=r['handler_steps'];hp=pairs[len(r['steps'])+1:-1]
            assert len(hs)==len(hp)==r['handler_verified_instruction_count']==8
            for index,(step,pair) in enumerate(zip(hs,hp)):
                assert pair['mode']=='s' and pair['before']==step['before'] and pair['after']==step['after']
                assert step['before']==(hs[index-1]['after'] if index else f['after'])
                i=instruction(md,loads,data,step['rip']);assert i.bytes.hex()==step['bytes_hex']
                begin=hp[index-1]['end'] if index else pairs[len(r['steps'])]['end']
                reads={(x['address'],len(bytes.fromhex(x['bytes_hex']))):bytes.fromhex(x['bytes_hex']) for x in step['reads']}
                for (at,n),raw in reads.items():assert observed_read(at,raw,begin,pair['start'])
                verify(i,step['before'],step['after'],lambda at,n:reads[(at,n)],step['writes_after'],system_state=system)
                for w in step['writes_after']:
                    at=w['address'];raw=bytes.fromhex(w['bytes_hex']);end=hp[index+1]['start'] if index+1<len(hp) else pairs[-1]['start']
                    assert observed_read(at,raw,pair['end'],end)
                    memory.write(at,raw);write_regions.append((at,raw))
                assert step['retired'] and i.mnemonic not in ('iretq','call','ret')
            n=r['nested_handler_fault'];pair=pairs[-1]
            assert pair['mode']=='c' and pair['before']==n['before']==hs[-1]['after'] and pair['after']==n['after']==r['final_registers']
            assert n['before']['rip']==0xffffffff80451fe1 and n['before']['rcx']==0x1dd
            raw=bytes.fromhex(n['frame_hex']);descriptor=bytes.fromhex(n['gate']['raw_hex'])
            assert n['gate']==f['gate'] and observed_read(n['gate_address'],descriptor,hp[-1]['end'],pair['start'])
            assert observed_read(n['frame_address'],bytes.fromhex(n['stack_before_hex']),hp[-1]['end'],pair['start'])
            assert memory.read(n['frame_address'],48).hex()==n['stack_before_hex']
            assert observed_read(n['frame_address'],raw,pair['end'],len(exchanges))
            assert validate_gp_frame(n['before'],n['after'],raw,n['gate'])==n['verified']
            memory.write(n['frame_address'],raw);write_regions.append((n['frame_address'],raw))
            assert r['fault_writes']==[dict(address=x['frame_address'],bytes_hex=x['frame_hex']) for x in (f,n)]
            partial_raw=bytes.fromhex(r['partial_trapframe_hex']);partial_at=r['partial_trapframe_address']
            assert observed_read(partial_at,partial_raw,pair['end'],len(exchanges))
            assert memory.read(partial_at,len(partial_raw))==partial_raw
            assert validate_partial_frame(f,partial_raw)==r['partial_trapframe_verified']
            assert r['initial_cpu_frame_final_hex']==f['frame_hex']==memory.read(f['frame_address'],48).hex()
            result.update(handler_instructions_executed=8,handler_retired_instructions=8,baseline_retired_instructions=15806,
                nested_faulting_rdmsr=0xffffffff80451fe1,nested_msr=0x1dd,nested_fault_retired=False,
                nested_error_code=0,initial_exception_frame_unmodified=True,software_trap_type=9,
                native_handler_reentry_instructions_executed=0,wrmsr_retried=False,wrmsr_skipped=False,
                iretq_executed=False,panic_observed=False,debugger_entry_observed=False,
                classification='Case C: unsupported diagnostic MSR before exception dispatch')
    result.update(verify_capture_memory(directory,r,c,data,write_regions))
    result.update(native_pcpu_and_dpcpu_returned=True,
        native_gdt_idt_and_gs_installed=True,cpu_identification_routine_returned=True,
        furthest_native_call=0xffffffff80a19c30,stop_before_wrmsr=0xffffffff80a19e0f,
        msr_index=0xc000010f,msr_value=1,main_init_completed=False,sony_userspace=False,
        first_init_process_requires_further_kernel_initialization=True)
    if native_fault:result['faulting_wrmsr']=result.pop('stop_before_wrmsr')
    return result


def main():
    assert sha256(KERNEL)==EXPECTED
    result=dict(schema='globe700-preload-independent-validation-v1',qemu_launched_by_verifier=False,
        measured_profiles=verify_profiles(),
        bounded_timeout_capture=verify_capture(OUT/'execution',True),
        buffered_rsp_capture=verify_capture(OUT/'buffered-rsp'),original_kernel_unchanged=True)
    write_json(OUT/'validation.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':main()
