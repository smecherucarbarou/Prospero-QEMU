"""Reproducible opt-in A/B/C synthetic-memory runs on the existing QEMU."""
import argparse
import gzip
import gc
import importlib.util
import json
import os
from pathlib import Path
import sys
import subprocess
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))

from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.artifacts import gzip_stream
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.globe_preload_probe import prepare,system_context
from ps5lab.globe_handoff_probe import run_once
from ps5lab.mpbs_lab import LabMemory,prepare_lab,observe_final_fault
from ps5lab.sony_msr_probe import QEMU,EXPERIMENT_CPU
from ps5lab.pmap_lab import prepare_pmap,PmapMemory
from ps5lab.pmap_cr3 import observe_dependency


def main():
    p=argparse.ArgumentParser()
    p.add_argument('--ram-profile-dir',type=Path,help='Opt-in measured larger RAM profile; rejects mismatched fast-prefix references')
    p.add_argument('--native-init-scan-batch',action='store_true',help='Opt-in bounded native availability scan with semantic endpoint/RAM verification; excluded from RSP counts')
    p.add_argument('--native-invlpg-batch',action='store_true',help='Verified native INVLPG range loops with complete endpoint and physical postimage checks')
    p.add_argument('--compact-native-snapshots',action='store_true',help='Archive newly validated native batch snapshots and reuse identical images')
    p.add_argument('--native-budget-batches',action='store_true',help='Use calibrated QEMU icount virtual deadlines for native integer windows')
    p.add_argument('--sony-cpuid-hle-continue',action='store_true',help='Experimental selector-1F activation of measured QEMU CPU identity mediation')
    p.add_argument('--native-tsc-receipts',action='store_true',help='Separate QEMU build reports actual native TSC helper values for independent verification')
    p.add_argument('--mp4-assist-mmio',action='store_true',help='Experimental retention of four MP4 assist configuration words; no engine/completion modeled')
    p.add_argument('--native-msgbuf-owner',action='store_true',help='Track the original native message-buffer carve in existing backed high RAM')
    p.add_argument('--native-xstate-receipts',action='store_true',help='Verify native XSETBV with measured CPU capabilities and read-only XCR0 readback')
    p.add_argument('--native-loader-allocation-continuity',action='store_true',help='Retain the existing backed loader stack/DPCPU mappings across native CR3')
    p.add_argument('--native-sysinit-sort-batch',action='store_true',help='Native SYSINIT ordering loop with exact endpoint/icount and RAM postimage verification')
    p.add_argument('--native-bios-reads',action='store_true',help='Capture actual BDA/EBDA/BIOS bytes for original native firmware mappings; no RAM or PTE creation')
    p.add_argument('--native-acpi-reads',action='store_true',help='Read-only snapshot of live reserved pc.ram reached by the native RSDP root-pointer read')
    p.add_argument('--native-elf-bulk-access',action='store_true',help='Validate bounded bulk reads/writes within one existing original RW ELF segment page by page')
    p.add_argument('--native-vm-boot-owner',action='store_true',help='Capture existing RAM selected by original native VM startup from phys_avail, before initialization')
    p.add_argument('--native-vm-page-init-batch',action='store_true',help='Execute the observed native VM page tagging loop with verified endpoint, icount and complete memory snapshots')
    p.add_argument('--native-vm-freepages-batch',action='store_true',help='Verify and execute native physical free-page loops, including existing boot stack snapshots')
    p.add_argument('--reserve-native-cr3-arena',action='store_true',help='Declare the existing experimental page-table arena non-reclaimable in the laboratory EFI handoff')
    p.add_argument('--titania-uart-compat',action='store_true',help='Opt-in Titania MMIO config latch with separately built QEMU')
    p.add_argument('--sony-tmr-hle-continue',action='store_true',help='Experimental exact-site Sony TMR and synchronous command-0x75 HLE; no SVM exit claimed')
    p.add_argument('--execute',action='store_true')
    p.add_argument('--profile',action='append',required=True,type=Path)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--max-steps',type=int,default=40000)
    p.add_argument('--checkpoint-on-stop',action='store_true',help='Save stopped QEMU CPU/device/RAM state before exit; observer resume is separate')
    p.add_argument('--resume-observer',type=Path,help='Resume a locally generated, digest-bound QEMU and observer checkpoint')
    p.add_argument('--native-forward-qemu',action='store_true',help='Use the separately built QEMU with MP4/Titania migration')
    p.add_argument('--execution-budget',type=float,help='Graceful bounded native execution seconds before checkpoint/export')
    p.add_argument('--defer-replay',action='store_true',help='Keep online checks; defer full offline replay without claiming it passed')
    p.add_argument('--timeout',type=int,default=240)
    p.add_argument('--fast-prefix-reference',type=Path,help='Optional independently verified short trace for passive prefix cross-check')
    p.add_argument('--observe-final-page-fault',action='store_true',help='Attempt the measured first unmapped pmap REP store and stop at native handler entry')
    p.add_argument('--observe-vmmcall',action='store_true',help='Read-only VMMCALL register, argument and return-path diagnostics; stop before execution')
    p.add_argument('--sony-hv-integration-probe',action='store_true',help='Read-only original Sony call-site/ownership bridge to HV registry; no service execution')
    p.add_argument('--sony-tmr-contract-probe',action='store_true',help='Compare live original Sony state with the existing TMR policy; retain the stop')
    p.add_argument('--vmmcall-hle-lab',action='store_true',help='Opt-in strict HLE research policy; original Sony call always retains its real stop')
    p.add_argument('--pmap-profile',action='append',type=Path,help='Explicit default-off early pmap mapping candidate(s); requires one MPBS profile')
    args=p.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    profiles=ROOT/'evidence/globe700-sony-msr/profiles'
    ram=json.loads((profiles/'ram-report.json').read_text())
    cpuid=json.loads((profiles/'cpuid-hypervisor-profile.json').read_text())
    assert sha256(KERNEL)==EXPECTED
    assert ram['qemu_sha256']==cpuid['qemu_sha256']==sha256(QEMU)
    suite=json.loads((ROOT/'evidence/globe700-sony-msr/runtime-suite.json').read_text())
    assert suite['passed'] and suite['qemu_sha256']==sha256(QEMU)
    execution_qemu=QEMU
    if args.titania_uart_compat:
        if not args.sony_tmr_hle_continue:raise ValueError('Titania continuation requires Sony TMR opt-in')
        receipt=json.loads((ROOT/'evidence/titania-uart-continuation/build.json').read_text())
        execution_qemu=Path(receipt['binary'])
        assert receipt['stock_sha256']==sha256(QEMU) and receipt['qemu_sha256']==sha256(execution_qemu)
    execution_cpu=EXPERIMENT_CPU
    if args.sony_cpuid_hle_continue:
        if not args.titania_uart_compat or not args.ram_profile_dir:raise ValueError('Sony CPUID continuation requires Titania/TMR and measured RAM')
        receipt=json.loads((ROOT/'evidence/sony-cpuid-continuation/build.json').read_text())
        assert all(sha256(p)==h for p,h in receipt['preserved'].items())
        execution_qemu=Path(receipt['binary']);assert sha256(execution_qemu)==receipt['qemu_sha256']
        execution_cpu+=',x-ps5lab-cpuid-masquerade=on'
    if args.native_tsc_receipts:
        if not args.sony_cpuid_hle_continue:raise ValueError('Native TSC receipts require the Sony CPUID continuation profile')
        receipt=json.loads((ROOT/'evidence/native-tsc-continuation/build.json').read_text())
        assert all(sha256(p)==h for p,h in receipt['preserved'].items())
        execution_qemu=Path(receipt['binary']);assert sha256(execution_qemu)==receipt['qemu_sha256']
    if args.mp4_assist_mmio:
        if not args.native_tsc_receipts:raise ValueError('MP4 continuation requires native TSC receipt profile')
        receipt=json.loads((ROOT/'evidence/native-mp4-continuation/build.json').read_text())
        assert all(sha256(p)==h for p,h in receipt['preserved'].items())
        execution_qemu=Path(receipt['binary']);assert sha256(execution_qemu)==receipt['qemu_sha256']
    if args.native_xstate_receipts:
        if not args.native_msgbuf_owner:raise ValueError('Native XSTATE continuation requires the message-buffer profile')
        receipt=json.loads((ROOT/'evidence/native-xstate-continuation/build.json').read_text())
        assert all(sha256(p)==h for p,h in receipt['preserved'].items())
        execution_qemu=Path(receipt['binary']);assert sha256(execution_qemu)==receipt['qemu_sha256']
    if args.native_forward_qemu:
        receipt=json.loads((ROOT/'evidence/native-forward/build.json').read_text())
        assert all(sha256(p)==h for p,h in receipt['preserved'].items())
        execution_qemu=Path(receipt['binary']);assert sha256(execution_qemu)==receipt['qemu_sha256']
    prepare_qemu=QEMU
    if args.ram_profile_dir:
        if not args.sony_tmr_hle_continue:raise ValueError('Large RAM requires opt-in native continuation')
        profiles=args.ram_profile_dir.resolve()
        ram=json.loads((profiles/'ram-report.json').read_text());cpuid=json.loads((profiles/'cpuid-hypervisor-profile.json').read_text())
        assert ram.get('experimental_large_ram') and ram['qemu_sha256']==cpuid['qemu_sha256']==sha256(execution_qemu)
        if args.fast_prefix_reference:
            reference=json.loads((args.fast_prefix_reference/'report.json').read_text())
            if reference.get('fast_prefix'):
                raise ValueError('Fast-prefix reference must contain the fully stepped entry prefix; use its original scalar reference')
            proof=json.loads((args.fast_prefix_reference/'independent-verification.json').read_text())
            previous=reference['handoff']['plan']
            captured=json.loads((Path(previous['ram_profile_directory'])/'ram-report.json').read_text())
            assert proof['passed'] and previous['ram_bytes']==ram['memory_size_summary']['base-memory']
            assert captured['e820']==ram['e820'] and reference['qemu_sha256']==sha256(execution_qemu)
            del reference
        prepare_qemu=execution_qemu
    if args.reserve_native_cr3_arena:
        if args.fast_prefix_reference:raise ValueError('Changed EFI ownership requires a new fully stepped entry prefix')
        if not args.pmap_profile or len(args.pmap_profile)!=1 or not json.loads(args.pmap_profile[0].read_text()).get('native_cr3_kernel_map_lab',{}).get('enabled'):
            raise ValueError('Native CR3 arena reservation requires one enabled CR3 laboratory profile')
    baseline=prepare(profiles=profiles,qemu=prepare_qemu,output=args.output/'baseline',audit_paging=True,
                     reserve_native_cr3_arena=args.reserve_native_cr3_arena)
    if args.ram_profile_dir:baseline[4]['plan']['ram_profile_directory']=str(profiles)
    summaries=[]
    if args.pmap_profile and len(args.profile)!=1:raise ValueError('Select one unchanged MPBS profile for the pmap matrix')
    jobs=[(args.profile[0],p) for p in args.pmap_profile] if args.pmap_profile else [(p,None) for p in args.profile]
    for path,pmap_path in jobs:
        cfg=json.loads(path.read_text())
        if cfg.get('enabled') is not True:
            raise ValueError('Runner requires explicit enabled synthetic configuration')
        pmap_cfg=json.loads(pmap_path.read_text()) if pmap_path else None
        if args.reserve_native_cr3_arena:pmap_cfg['native_cr3_kernel_map_lab']['rsp_metadata']=True
        output=args.output/(pmap_cfg['name'] if pmap_cfg else cfg['name'])
        prepared,lab=prepare_lab(baseline,cfg,ram,output)
        prepared,pmap_proof=prepare_pmap(prepared,pmap_cfg,ram,output)
        if args.sony_tmr_hle_continue:
            if not pmap_proof:raise ValueError('Sony TMR HLE requires explicit native pmap profile')
            prepared[4]['plan']['sony_tmr_hle_continue']=True
        if args.titania_uart_compat:prepared[4]['plan']['titania_uart_compat']=True
        if args.sony_cpuid_hle_continue:prepared[4]['plan']['sony_cpuid_hle_continue']=True
        if args.native_tsc_receipts:prepared[4]['plan']['native_tsc_receipts']=True
        if args.mp4_assist_mmio:prepared[4]['plan']['mp4_assist_mmio']=True
        if args.native_msgbuf_owner:
            if not args.mp4_assist_mmio:raise ValueError('Native message-buffer continuation requires the MP4/TSC profile')
            prepared[4]['plan']['native_msgbuf_owner']=True
        if args.native_xstate_receipts:prepared[4]['plan']['native_xstate_receipts']=True
        if args.native_loader_allocation_continuity:
            if not args.native_xstate_receipts:raise ValueError('Loader allocation continuity requires the Sony XSTATE profile')
            prepared[4]['plan']['native_loader_allocation_continuity']=True
        if args.native_sysinit_sort_batch:
            if not args.native_loader_allocation_continuity:raise ValueError('SYSINIT ordering requires loader continuity')
            prepared[4]['plan']['native_sysinit_sort_batch']=True
        if args.native_bios_reads:
            if not args.native_sysinit_sort_batch:raise ValueError('Native BIOS reads require SYSINIT continuation')
            prepared[4]['plan']['native_bios_reads']=True
        if args.native_acpi_reads:
            if not args.native_bios_reads:raise ValueError('Native ACPI reads require captured native BIOS discovery')
            prepared[4]['plan']['native_acpi_reads']=True
        if args.native_elf_bulk_access:
            if not args.native_acpi_reads:raise ValueError('Native ELF bulk continuation requires ACPI discovery')
            prepared[4]['plan']['native_elf_bulk_access']=True
        if args.native_vm_boot_owner:
            if not args.native_elf_bulk_access:raise ValueError('Native VM boot ownership requires native ELF continuation')
            prepared[4]['plan']['native_vm_boot_owner']=True
            prepared[4]['plan']['native_vm_boot_contract_version']=2
        if args.native_vm_page_init_batch:
            if not args.native_vm_boot_owner:raise ValueError('Native VM page batching requires native VM boot ownership')
            prepared[4]['plan']['native_vm_page_init_batch']=True
        if args.native_vm_freepages_batch:
            if not args.native_vm_page_init_batch:raise ValueError('Native free-page batching requires native VM page initialization')
            if not args.reserve_native_cr3_arena:raise ValueError('Native free-page batching requires non-reclaimable native CR3 arena ownership')
            prepared[4]['plan']['native_vm_freepages_batch']=True
        if args.sony_tmr_hle_continue and args.ram_profile_dir:
            prepared[4]['plan']['native_scratch_pte_container']=True
        if args.native_init_scan_batch:
            if not args.sony_tmr_hle_continue or not args.ram_profile_dir or not args.pmap_profile:
                raise ValueError('Native scan batch requires measured large RAM, Sony continuation and pmap profile')
            prepared[4]['plan']['native_init_scan_batch']=True
        if args.native_invlpg_batch:prepared[4]['plan']['native_invlpg_batch']=True
        if args.compact_native_snapshots:prepared[4]['plan']['compact_native_snapshots']=True
        if args.native_budget_batches:
            if not args.native_forward_qemu:raise ValueError('Native deadlines require the separately verified QEMU build')
            prepared[4]['plan'].update(native_budget_batches=True,native_window_batches=True)
        hle_profile=None
        if args.vmmcall_hle_lab:
            from ps5lab.vmmcall_hle import load_profile
            hle_profile=load_profile(opt_in=True)
            write_json(output/'vmmcall-hle-profile.json',hle_profile)
        if pmap_cfg:write_json(output/'pmap-config.json',pmap_cfg)
        source_paths=['ps5lab/harness.py','ps5lab/mpbs_lab.py','ps5lab/mpbs_trace.py','ps5lab/globe_handoff_probe.py','ps5lab/globe_preload_probe.py',
                      'ps5lab/x86_effects.py','ps5lab/paging_harness.py','ps5lab/early_paging.py','ps5lab/gdb_remote.py',
                      'scripts/run-mpbs-lab.py','scripts/verify-mpbs-lab.py','ps5lab/pmap_lab.py','ps5lab/pmap_batch.py','ps5lab/pmap_cr3.py','ps5lab/native_cr3_lab.py','ps5lab/vmmcall_observer.py','ps5lab/vmmcall_verify.py','ps5lab/vmmcall_hle.py','configs/vmmcall-hle-lab.json','guest/sony/globe-entry-probe.asm']
        source_paths+=['ps5lab/native_window.py','ps5lab/memory_fork.py','ps5lab/observer_checkpoint.py','ps5lab/checkpoint.py','ps5lab/journal.py','ps5lab/snapshot_store.py',
                       'qemu-overlay/hw/misc/ps5-native-budget.c','qemu-overlay/hw/misc/ps5-mp4-assist.c']
        if pmap_cfg and pmap_cfg.get('native_cr3_kernel_map_lab',{}).get('tmr_continuation_pages') is True:
            source_paths.append('ps5lab/tmr_pmap_audit.py')
        provenance=dict(argv=sys.argv,python_executable=sys.executable,python_version=sys.version,
                        pythonpath=os.environ.get('PYTHONPATH'),
                        git_head_at_launch=subprocess.check_output(['git','rev-parse','HEAD'],cwd=ROOT,text=True).strip(),
                        qemu_sha256=sha256(execution_qemu),kernel_sha256=EXPECTED,
                        source_sha256={p:sha256(ROOT/p) for p in source_paths})
        if args.titania_uart_compat:source_paths.append('qemu-overlay/hw/char/ps5-titania-uart.c')
        if args.sony_tmr_hle_continue:
            source_paths.append('ps5lab/experimental_hv/sony_tmr_hle.py')
        if args.sony_cpuid_hle_continue:
            source_paths += ['ps5lab/experimental_hv/sony_cpuid_hle.py','qemu-overlay/target/i386/ps5-cpuid-personality.inc','scripts/build-sony-cpuid-compat.py']
        if args.native_tsc_receipts:
            source_paths += ['qemu-overlay/target/i386/ps5-native-tsc-receipt.inc','scripts/build-sony-tsc-receipt.py']
        if args.mp4_assist_mmio:
            source_paths += ['qemu-overlay/hw/misc/ps5-mp4-assist.c','scripts/build-sony-mp4-compat.py']
        if args.native_xstate_receipts:
            source_paths += ['qemu-overlay/target/i386/ps5-xcr0-readback.inc','scripts/build-sony-xstate-readback.py']
        if args.native_sysinit_sort_batch:source_paths.append('ps5lab/sony_sysinit.py')
        if args.sony_hv_integration_probe or args.sony_tmr_contract_probe or args.sony_tmr_hle_continue:
            for name in ('sony_probe.py','dispatcher.py','services.py','state.py','memory.py','tmr.py','mailbox.py','descriptor.py'):
                source_paths.append('ps5lab/experimental_hv/'+name)
            provenance['source_sha256']={p:sha256(ROOT/p) for p in source_paths}
        write_json(output/'reproducibility.json',provenance)
        source_snapshot={p:(ROOT/p).read_text(encoding='utf-8') for p in source_paths}
        (output/'source-snapshot.json.gz').write_bytes(gzip.compress(json.dumps(source_snapshot).encode(),mtime=0))
        write_json(output/'config.json',cfg)
        if not args.execute:
            print(json.dumps(dict(profile=cfg['name'],execution=False,manifest=str(output/'manifest.json'))))
            continue
        system=system_context(cpuid)
        if args.sony_tmr_hle_continue:system['_sony_tmr_hle_continue']=True
        if args.native_xstate_receipts:system['_native_xstate_receipts']=True
        system.update(_sony_msr_experiment=True,_sony_shadow={n:0 for n in range(0xc000010f,0xc0000118)})
        def memory(c,data,words,plan):
            return (PmapMemory if pmap_proof else LabMemory)(c,data,words,plan,Path(prepared[4]['preload_path']).read_bytes()[:plan['preload_bytes']])
        r=run_once(output,prepared=prepared,memory_factory=memory,system_state=system,ram_profile=ram,
                   max_steps=args.max_steps,timeout_seconds=args.timeout,complete_large_rep=True,
                   previous_frontier=17280,qemu=execution_qemu,cpu_argument=execution_cpu,laboratory=lab,
                   fast_prefix_reference=args.fast_prefix_reference,
                   observe_vmmcall=args.observe_vmmcall,
                   sony_hv_integration_probe=args.sony_hv_integration_probe,
                   sony_tmr_contract_probe=args.sony_tmr_contract_probe,
                   sony_tmr_hle_continue=args.sony_tmr_hle_continue,
                   checkpoint_on_stop=args.checkpoint_on_stop,
                   resume_observer=args.resume_observer,execution_budget_seconds=args.execution_budget,
                   vmmcall_hle_profile=hle_profile,
                   dependency_observer=observe_dependency if pmap_cfg and pmap_cfg.get('observe_cr3_switch') else observe_final_fault if args.observe_final_page_fault else None)
        if 'final_registers' not in r:
            write_json(output/'summary.json',dict(run_dir=r['run_dir'],observer_error=r.get('observer_error'),
                       stop_reason='observer-failed-before-verification',independent_verification_passed=False))
            raise RuntimeError(r.get('observer_error','Observer returned no final architectural state'))
        summary={k:r.get(k) for k in ('run_dir','verified_instruction_count','stop_reason','dependency',
                    'completed_routines','dynamic_returns_after_frontier','kernel_exception_vectors','observer_error',
                    'timeout_reached','original_unchanged','qemu_unchanged')}
        if r.get('native_page_fault'):summary['native_page_fault']=r['native_page_fault']
        if r.get('vmmcall_observation'):summary['vmmcall_observation_path']=str(output/'vmmcall-observation.json')
        if r.get('sony_hv_integration_probe'):summary['sony_hv_integration_path']=str(output/'sony-hv-integration.json')
        if r.get('sony_tmr_contract'):summary['sony_tmr_contract']=r['sony_tmr_contract']
        if r.get('vmmcall_hle'):summary['vmmcall_hle_decision']=r['vmmcall_hle']['decision']
        if r.get('native_cr3_kernel_map_lab'):summary['native_cr3_kernel_map_lab']=r['native_cr3_kernel_map_lab']
        frontier=r.get('frontier_retirement')
        summary.update(profile=pmap_cfg['name'] if pmap_cfg else cfg['name'],frontier_retired=bool(frontier and frontier['retired']),
                       frontier_read=frontier['reads'] if frontier else None,
                       subsequent_rip=frontier['after']['rip'] if frontier else None,
                       synthetic_read_events=len(r.get('synthetic_memory_reads',[])),
                       full_kernel_initialization=r['full_kernel_initialization'],sony_userspace=r['sony_userspace'])
        if pmap_proof:
            summary.update(pmap_mapping=pmap_proof,pmap_rep_events=r.get('pmap_rep_events',[]))
        summary.update(kernel_sha256=EXPECTED,qemu_sha256=r['qemu_sha256'],
                       paging_state={k:r['final_registers'][k] for k in ('cr0','cr2','cr3','cr4','efer')},
                       next_rip=r['final_registers']['rip'],pmap_returned=r.get('pmap_returned',False),
                       verification_method='RSP effect-verified suffix; passive inferred prefix' if r.get('fast_prefix') else 'Complete original-instruction RSP replay and physical snapshots')
        if r.get('fast_prefix'):
            summary.update(fast_prefix=r['fast_prefix'],inferred_total_original_instructions=r.get('inferred_total_original_instructions'),
                           verified_instruction_count_scope='Suffix only')
        if r.get('instrumented_batch_instructions'):
            summary.update(instrumented_batch_events=r['instrumented_batch_instructions'],mixed_instruction_event_total=r['mixed_instruction_event_total'],
                           verification_method='RSP effect-verified instructions excluding native batch events; mixed events are not a retired-instruction total')
            if r.get('fast_prefix'):summary['verification_method']='Inferred prefix, independently RSP-verified scalar/REP suffix, instrumented native batches; not a retired-instruction total'
        write_json(output/'summary.json',summary)
        summaries.append(summary)
        write_json(args.output/'comparison.json',summaries)
        if args.defer_replay:
            summary['independent_verification_passed']=False
            summary['independent_verification_status']='deferred; online register, memory, paging and icount checks retained'
            summary['sysinit_callbacks_completed']=r.get('sysinit_callbacks_completed',0)
            summary['sysinit_reached']=r.get('sysinit_reached',False)
            summary['sysinit_dispatch_completed']=r.get('sysinit_dispatch_completed',False)
            summary['sysinit_callbacks']=r.get('sysinit_callbacks',[])
            summary['observer_checkpoint']=r.get('observer_checkpoint')
            write_json(output/'summary.json',summary)
            if r.get('observer_error') or r['timeout_reached'] or not r['original_unchanged'] or not r['qemu_unchanged']:
                raise RuntimeError('Observer failed; captured state retained without verification credit')
            print(json.dumps(summary),flush=True)
            continue
        # Preserve full raw captures compactly without removing their original run copies.
        for name in ('report.json','gdb-transcript.json','qmp.json'):
            gzip_stream(output/name,output/(name+'.gz'))
        if r.get('observer_error') or r['timeout_reached']:
            raise RuntimeError('Observer failed; preserved capture must be diagnosed')
        comparison_inputs=dict(independently_verified_total=None if r.get('fast_prefix') else r['verified_instruction_count'],
                               inferred_total=r.get('inferred_total_original_instructions'),
                               rep_completed=any(e['retired'] for e in r['pmap_rep_events']),dependency=r.get('dependency'))
        # Independent replay reloads the saved capture; do not retain two large
        # instruction histories in memory at once.
        del r
        gc.collect()
        spec=importlib.util.spec_from_file_location('independent_mpbs',ROOT/'scripts/verify-mpbs-lab.py')
        verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
        proof=verifier.verify_capture(output)
        summary.update(independent_verification_passed=proof['passed'],entered_native_pmap=proof['entered_native_pmap'])
        summary['completed_original_calls']=proof['completed_original_calls_after_frontier']
        summary['pmap_returned']=proof['pmap_returned']
        summary['sysinit_reached']=proof['sysinit_reached']
        summary['main_initialization_returned']=proof['main_initialization_returned']
        summary['longest_consecutive_verified_instructions']=proof['longest_consecutive_verified_instructions']
        if pmap_proof:
            comparison=dict(previous_record='evidence/mpbs-runtime-lab/confirmed/C-selector20/independent-verification.json',
                previous_independent_total=31053,**comparison_inputs,
                pmap_returned=proof['pmap_returned'],next_rip=summary['next_rip'])
            write_json(output/'comparison-to-31053.json',comparison)
        write_json(output/'summary.json',summary);write_json(args.output/'comparison.json',summaries)
        print(json.dumps({k:summary.get(k) for k in ('profile','verified_instruction_count','inferred_total_original_instructions',
                'frontier_retired','stop_reason','dependency','entered_native_pmap','independent_verification_passed')}),flush=True)


if __name__=='__main__':main()
