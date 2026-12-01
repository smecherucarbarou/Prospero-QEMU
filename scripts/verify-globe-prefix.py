"""Recalculate the new execution milestone offline; never starts QEMU."""
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,TABLES,NX,walk,make_tables
from ps5lab.globe_prefix_probe import OUT,STOP,INIT,admitted_rows,validate_steps
from ps5lab.harness import ROOT,sha256,write_json


def main():
    r=json.loads((OUT/'report.json').read_text());h=r['handoff'];run=Path(r['run_dir'])
    validate_steps(r['steps'],h['plan'])
    assert sha256(KERNEL)==EXPECTED and r['original_unchanged'] and r['qemu_unchanged']
    assert r['qemu_process_count']==1 and r['qemu_exit_code']==0
    assert not r['timeout_reached'] and not r['trace_limit_reached'] and not r['kernel_exception_vectors']
    assert not r.get('observer_error') and r['final_registers']['rip']==STOP
    assert r['steps'][8]['after']['rip']==INIT and r['steps'][9]['before']['rip']==INIT
    sends=[x['send'] for x in json.loads((OUT/'gdb-transcript.json').read_text()) if 'send' in x]
    assert sends.count('s')==28 and sends.count('c')==1
    assert not any(x.startswith(('M','X','P','G','Z0')) or x=='D' for x in sends)
    c=inspect_elf64(KERNEL);ls=[s for s in c['program_headers'] if s['type']==1]
    source=KERNEL.read_bytes()
    for row in admitted_rows():
        raw=bytes.fromhex(row['bytes_hex']);off=file_offset(ls,row['rip'],len(raw))
        assert source[off:off+len(raw)]==raw
    for name in ('before_segments','after_segments'):
        assert {x['index']:x['sha256'] for x in r[name]}=={s['index']:s['sha256'] for s in ls}
    blob=(OUT/'observed-tables.bin').read_bytes()
    tables,mapping=make_tables(h['segment_mapping'],(run/'loader.bin').stat().st_size)
    assert len(blob)==len(tables)
    for va,m in mapping.items():
        got=walk(blob,va);pte=got['steps'][-1]['entry']
        assert got['physical']==m['pa'] and bool(pte&2)==m['writable'] and bool(pte&NX)==(not m['executable'])
    assert not walk(blob,0x9bf4c)['present'] and not walk(blob,0x9bf54)['present'] and not walk(blob,0x9b6f4)['present']
    assert not walk(blob,h['plan']['module_page'])['present']
    assert r['entry_argument_bytes_hex']==struct.pack('<III',0,h['plan']['module_pfn'],h['plan']['end_pfn']).hex()
    entry=r['entry_registers']
    assert (entry['cr0'],entry['cr3'],entry['cr4'],entry['efer'],entry['cs'],entry['ss'])==(0x80010033,TABLES,0x20,0xd00,8,16)
    assert all(entry[n]==0 for n in ('fs_base','gs_base','k_gs_base'))
    # The new flag store changes genuine BSS, rather than a printed marker.
    flag=r['steps'][21]
    assert flag['memory_before']['bytes_hex']=='00000000' and flag['memory_after']['bytes_hex']=='01000000'
    free=r['steps'][27]
    assert free['memory_before']['bytes_hex']=='00'*8
    assert int.from_bytes(bytes.fromhex(free['memory_after']['bytes_hex']),'little')==h['plan']['reservation_end']
    validation=dict(schema='globe700-prefix-verification-v1',qemu_launched_by_verifier=False,
        execution_attempts_for_new_experiment=1,original_instructions_verified=28,new_frontier_instructions=24,
        initialization_function_entered=INIT,initialization_function_completed=False,
        real_bss_flag_zero_to_one=True,real_bss_lab_end_pointer_store=True,
        all_registers_and_defined_flags_checked=True,admitted_step_memory_effects_checked=True,
        source_instructions_unchanged=True,file_backed_segments_unchanged=True,
        page_mappings_and_permissions_checked=len(mapping),low_metadata_guard_verified=True,
        no_debugger_memory_or_register_writes=True,no_security_checks_skipped=True,
        sony_argument_values_authenticated=False,full_kernel_initialization=False,sony_userspace=False,
        stop_rip=STOP,unexecuted_read_address=0x9bf4c,original_input_sha256=sha256(KERNEL))
    write_json(OUT/'validation.json',validation)
    print(json.dumps(validation,indent=2))


if __name__=='__main__':main()
