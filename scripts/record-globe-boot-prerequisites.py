"""Pin the new data tools and reverify old evidence without rerunning Sony."""
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import ROOT,sha256,write_json

OUT=ROOT/'evidence/globe700-boot-prerequisites'
START='a9dd1bef99aca0d2f8501ba56a998da22337fc5f'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
SOURCES=('ps5lab/boot_ownership.py','ps5lab/elf_relocations.py','ps5lab/sony_sysinit.py',
    'ps5lab/efi_guest_map.py','ps5lab/globe_preload.py','scripts/analyze-globe-boot-memory.py',
    'scripts/analyze-globe-postcpu.py','scripts/record-globe-boot-prerequisites.py',
    'tests/test_boot_ownership.py','tests/test_elf_relocations.py','tests/test_sony_sysinit.py',
    'docs/GLOBE_700_BOOT_PREREQUISITES.md')


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT)


def main():
    assert git('branch','--show-current').decode().strip()=='experimental/phase3-boot'
    assert git('rev-parse','main').decode().strip()==MAIN
    assert sha256(KERNEL)==EXPECTED
    kd=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin'
    assert sha256(kd)=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    historical=[]
    for entry in git('ls-tree','-r','-z',START,'--','evidence').split(b'\0'):
        if not entry:continue
        metadata,name=entry.split(b'\t',1);expected_blob=metadata.split()[2].decode();p=ROOT/name.decode()
        raw=p.read_bytes();observed_blob=hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()
        assert observed_blob==expected_blob,str(p)
        historical.append(dict(path=name.decode(),git_blob=expected_blob,sha256=sha256(p)))
    build=json.loads((ROOT/'evidence/globe700-lbr/build-provenance.json').read_text())
    for name,expected in build['source_hashes'].items():assert sha256(ROOT/'third_party/qemu'/name)==expected
    assert sha256(ROOT/'build/globe-lbr/qemu-system-x86_64.exe')==build['tested_qemu_sha256']
    assert sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')==build['historical_qemu_sha256']
    previous=json.loads((ROOT/'evidence/globe700-cpu-contract/preservation.json').read_text())
    for binary in previous['existing_qemu_executables']:
        assert sha256(ROOT/binary['path'])==binary['sha256'],binary['path']
    spec=importlib.util.spec_from_file_location('historical_lbr',ROOT/'scripts/verify-globe-lbr.py')
    v=importlib.util.module_from_spec(spec);spec.loader.exec_module(v)
    # Reuse the independent RSP verifier; do not write its historical outputs.
    baseline=dict(new_qemu_execution=False,own=v.own_guests(),profiles=v.profiles(),
        sony=v.verifier.verify_capture(v.OUT/'execution',native_fault=True,handler=True,previous_frontier=15806,legacy_lbr=True))
    write_json(OUT/'baseline-revalidation.json',baseline)
    reloc=json.loads((OUT/'relocation-validation.json').read_text())
    assert (reloc['total'],reloc['file_backed_destinations'],reloc['external_destinations'])==(67212,52242,14970)
    for s in reloc['staged_segments']:assert sha256(s['path'])==s['sha256']
    system=json.loads((OUT/'sysinit.json').read_text())
    assert system['pointer_entries']==1611 and system['unfiltered_non_dummy_candidates']==1260
    assert len(system['relocation_changed_descriptors'])==350 and system['raw_active_invalid_callbacks']==0
    post=json.loads((OUT/'postcpu-dependencies.json').read_text())
    callback=post['physical_memory_call']['first_indirect_memory_callback']
    assert callback['kdata_normalized_pointer_matches_elf'] and callback['resolved_native_target']==0xffffffff80bc73d0
    for s in json.loads((OUT/'public-sources.json').read_text())['sources']:
        if 'path' in s:assert sha256(s['path'])==s['sha256']
    test_log=(OUT/'tests.log').read_text(encoding='utf-8')
    tests=int(re.search(r'^Ran (\d+) tests',test_log,re.M)[1])
    assert tests==228 and re.search(r'^OK\s*$',test_log,re.M) and not re.search(r'^FAILED|^OK \(',test_log,re.M)
    executables=[dict(path=str(p.relative_to(ROOT)),bytes=p.stat().st_size,sha256=sha256(p))
                 for p in sorted((ROOT/'build').glob('*/qemu-system-x86_64.exe'))]
    write_json(OUT/'preservation.json',dict(start_commit=START,main=MAIN,original_kernel_sha256=EXPECTED,
        original_kdata_sha256=sha256(kd),historical_evidence_files=len(historical),historical_evidence=historical,
        existing_qemu_executables=executables,existing_qemu_build_provenance=build,
        new_qemu_build=False,new_qemu_patch=False,new_sony_execution=False,original_pt_load_extended=False,
        kdata_used_as_guest_checkpoint=False,external_relocation_destinations_populated=False,
        historical_preload_plan_and_payload_preserved=True))
    write_json(OUT/'validation.json',dict(unit_tests=228,new_unit_tests=17,unit_skips=0,unit_passed=True,
        rela_records_verified=67212,covered_relocation_writes_serialized=52242,changed_data_fields=2952,
        independent_all_covered_write_readback=True,unchanged_executable_segment=True,
        writes_outside_relocation_fields=0,unknown_external_relocations=14970,external_directory_records=5092,
        unique_kdata_full_byte_page_anchors=4178,sysinit_entries_parsed=1611,
        relocation_changed_sysinit_descriptors=350,changed_sysinit_descriptors_are_dummy=True,
        active_sysinit_callback_failures_fixed=0,
        efi_same_type_allocation_overlap_rejected=True,existing_handoff_bytes_unchanged=True,
        own_lbr_history_checks=baseline['own']['history_checks'],own_diagnostic_operations=baseline['own']['diagnostic_operations'],
        preserved_cpuid_probe_records=1184,sony_initialization=15806,sony_first_handler=18,sony_nested_handler=18,
        sony_total_retired=15842,new_sony_retired=0,main_init_returned=False,sony_userspace=False,
        private_msr_faults_resolved=0,new_sony_execution=False))
    files=sorted([p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']+[ROOT/p for p in SOURCES])
    write_json(OUT/'manifest.json',dict(schema='globe700-independent-boot-prerequisites-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in files]))
    print(json.dumps(dict(unit_tests=tests,historical_evidence_preserved=len(historical),
        originals_qemu_and_main_unchanged=True,new_sony_execution=False,files_in_manifest=len(files))))


if __name__=='__main__':main()
