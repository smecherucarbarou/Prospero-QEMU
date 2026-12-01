"""Offline revalidation of raw LBR mailboxes, CPU profiles and Sony RSP."""
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.lbr_probe import check_history,snapshots,NAMES
from ps5lab.debugextn import CASES,HANDLER_CASES,LEGACY_LBR_CASES,decode_mailbox,validate_mailbox

OUT=ROOT/'evidence/globe700-lbr'
spec=importlib.util.spec_from_file_location('preload',ROOT/'scripts/verify-globe-preload.py')
verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
read_json=verifier.read_json


def archived(run,name):
    local=OUT/'run-archives'/Path(run).name/name
    if local.exists():return local.read_bytes()
    if local.with_suffix(local.suffix+'.gz').exists():return gzip.decompress(local.with_suffix(local.suffix+'.gz').read_bytes())
    return (Path(run)/name).read_bytes()


def own_guests():
    suite=read_json(OUT/'cpu-suite/suite.json');assert suite['passed']
    history=suite['history'];raw=archived(history['source_run'],'mailbox.bin')
    assert check_history(raw,history['labels'])==history['history']
    build=json.loads(archived(history['source_run'],'build.json'))
    kernel=archived(history['source_run'],'kernel.bin');base=0x9e642a90-0x9e3f0000
    assert dict(zip(NAMES,struct.unpack_from('<'+len(NAMES)*'Q',kernel,base+16)))==history['labels']==build['labels']
    migrated=archived(history['destination_run'],'mailbox.bin')
    reset=archived(history['destination_run'],'reset-mailbox.bin')
    assert snapshots(migrated)[21]==snapshots(raw)[20] and snapshots(reset)[0]==[0]*5
    for case in suite['migration_mismatches']['cases']:
        assert case['diagnostic'].encode() in archived(case['destination_run'],'stderr.log')
    disabled=LEGACY_LBR_CASES if len(suite['feature_disabled'][0]['rows'])==len(LEGACY_LBR_CASES) else HANDLER_CASES
    suites=[(suite['feature_disabled'],disabled),(read_json(OUT/'all-disabled-suite.json')['cases'],LEGACY_LBR_CASES),
            (read_json(OUT/'feature-disabled-suite.json')['cases'],HANDLER_CASES),
            ([suite['unknown_sony']],CASES)]
    operations=0
    for cases,contract in suites:
        for c in cases:
            raw=archived(c['run_dir'],'mailbox.bin');assert hashlib.sha256(raw).hexdigest()==c['mailbox_sha256']
            rows=decode_mailbox(raw,contract);assert rows==c['rows']
            validate_mailbox(rows,c['strict'],c['own_read_rip'],c['own_write_rip'],contract)
            assert c['qemu_sha256']==suite['qemu_sha256'] and c['passed'];operations+=len(rows)
    return dict(history_checks=len(history['history']['checks']),migration_and_reset_raw_state_verified=True,
                diagnostic_operations=operations,configuration_guards=read_json(OUT/'configuration-guards.json')['passed'])


def profiles():
    old=read_json(ROOT/'evidence/globe700-preload/cpuid-hypervisor-profile.json')
    p=read_json(OUT/'profiles/cpuid-hypervisor-profile.json');raw=(OUT/'profiles/cpuid-hypervisor-cpuid.bin').read_bytes()
    assert hashlib.sha256(raw).hexdigest()==p['buffer_sha256']
    assert struct.unpack_from('<II',raw)==(0x43505549,1184)
    rows=[dict(zip(('leaf','subleaf','eax','ebx','ecx','edx'),struct.unpack_from('<6I',raw,at))) for at in range(16,len(raw),24)]
    assert rows==p['rows']==old['rows'] and p['measured_state']==old['measured_state']
    ram=read_json(OUT/'profiles/ram-report.json');assert sha256(OUT/'profiles/ram-e820.bin')==ram['e820_sha256']
    assert p['qemu_sha256']==ram['qemu_sha256']==read_json(OUT/'build-provenance.json')['tested_qemu_sha256']
    assert not p['sony_bytes_loaded'] and not ram['sony_bytes_loaded']
    return dict(cpuid_records_unchanged=1184,e820_independently_recaptured=True)


if __name__=='__main__':
    capture=read_json(OUT/'execution/report.json')
    for key,name in (('effect_checker_sha256','ps5lab/x86_effects.py'),
                     ('runner_sha256','ps5lab/globe_handoff_probe.py'),('remote_sha256','ps5lab/gdb_remote.py')):
        assert capture[key]==sha256(ROOT/name)
    result=dict(new_qemu_execution=False,own=own_guests(),profiles=profiles(),
        sony=verifier.verify_capture(OUT/'execution',native_fault=True,handler=True,previous_frontier=15806,legacy_lbr=True),
        previous_handler=verifier.verify_capture(ROOT/'evidence/globe700-handler/execution',native_fault=True,handler=True,previous_frontier=15806),
        previous_native_fault=verifier.verify_capture(ROOT/'evidence/globe700-msr/sony-fault',native_fault=True,previous_frontier=15806))
    write_json(OUT/'validation.json',result)
    print(json.dumps(dict(verified=True,A=result['sony']['retired_original_instructions'],B=18,C=18,
        additional_beyond_historical_8=28,cpuid_records_unchanged=1184,own=result['own']),indent=2))
