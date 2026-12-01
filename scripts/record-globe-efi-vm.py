"""Preserve and revalidate evidence without starting a Sony execution attempt."""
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

OUT=ROOT/'evidence/globe700-efi-vm'
START='d99a8f6d062a258cde55e441060f1c15895a4437'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
SOURCES=('ps5lab/efi_vm.py','ps5lab/globe_preload.py','tests/test_efi_vm.py',
    'scripts/analyze-globe-efi-vm.py','scripts/verify-globe-efi-vm.py','scripts/probe-globe-vm-arithmetic.py',
    'scripts/record-globe-efi-vm.py','guest/boot/efi-vm-math.asm','guest/boot/efi-vm-math.c',
    'docs/GLOBE_700_EFI_VM.md','research/globe700-efi-vm-public/freebsd-vm_page.c')


def git(*args):return subprocess.check_output(['git',*args],cwd=ROOT)


def main():
    assert git('branch','--show-current').decode().strip()=='experimental/phase3-boot'
    assert git('rev-parse','main').decode().strip()==MAIN
    subprocess.run(['git','merge-base','--is-ancestor',START,'HEAD'],cwd=ROOT,check=True)
    assert sha256(KERNEL)==EXPECTED
    kd=KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin'
    assert sha256(kd)=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    historical=[]
    for entry in git('ls-tree','-r','-z',START,'--','evidence').split(b'\0'):
        if not entry:continue
        metadata,name=entry.split(b'\t',1);expected=metadata.split()[2].decode()
        path=ROOT/name.decode();raw=path.read_bytes()
        observed=hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()
        assert observed==expected,str(path)
        historical.append(dict(path=name.decode(),git_blob=expected,sha256=hashlib.sha256(raw).hexdigest()))
    previous=json.loads((ROOT/'evidence/globe700-cpu-contract/preservation.json').read_text())
    for binary in previous['existing_qemu_executables']:
        assert sha256(ROOT/binary['path'])==binary['sha256'],binary['path']
    build=json.loads((ROOT/'evidence/globe700-lbr/build-provenance.json').read_text())
    for name,expected in build['source_hashes'].items():assert sha256(ROOT/'third_party/qemu'/name)==expected
    assert sha256(ROOT/'build/globe-lbr/qemu-system-x86_64.exe')==build['tested_qemu_sha256']
    assert sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')==build['historical_qemu_sha256']
    public=json.loads((OUT/'public-sources.json').read_text())
    assert sha256(ROOT/public['path'])==public['sha256']
    spec=importlib.util.spec_from_file_location('historical_lbr',ROOT/'scripts/verify-globe-lbr.py')
    verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
    baseline=dict(new_qemu_execution=False,own=verifier.own_guests(),profiles=verifier.profiles(),
        sony=verifier.verifier.verify_capture(verifier.OUT/'execution',native_fault=True,handler=True,
            previous_frontier=15806,legacy_lbr=True))
    write_json(OUT/'baseline-revalidation.json',baseline)
    ownership=json.loads((OUT/'ownership.json').read_text())
    assert ownership['passed'] and ownership['handoff_bytes_unchanged']
    assert ownership['external_rela_destinations_quarantined']==14970
    assert ownership['conservative_vm_free_pages']==28243
    assert ownership['partial_vm_bytes_withheld']==20480
    assert ownership['page_tables']['existing_pages_unchanged']==17614
    assert ownership['page_tables']['new_pages']==10
    assert ownership['page_tables']['quarantine_pages_unmapped']==122
    arithmetic=json.loads((OUT/'authored-arithmetic.json').read_text())
    assert arithmetic['passed'] and len(arithmetic['records'])==15 and not arithmetic['sony_code_executed']
    assert sha256(ROOT/'build/globe-efi-vm/efi-vm-math.exe')==arithmetic['executable_sha256']
    for name,expected in arithmetic['sources'].items():assert sha256(ROOT/name)==expected
    windows=json.loads((OUT/'disassembly-windows.json').read_text())
    assert all(w['objdump_capstone_bytes_and_boundaries_agree'] for w in windows)
    tests_log=(OUT/'tests.log').read_text(encoding='utf-8')
    tests=int(re.search(r'^Ran (\d+) tests',tests_log,re.M)[1])
    assert tests==263 and re.search(r'^OK\s*$',tests_log,re.M) and not re.search(r'^FAILED|^OK \(',tests_log,re.M)
    preservation=dict(start_commit=START,main=MAIN,original_kernel_sha256=EXPECTED,original_kdata_sha256=sha256(kd),
        historical_evidence_files=len(historical),historical_evidence=historical,
        existing_qemu_executables=previous['existing_qemu_executables'],qemu_sources_unchanged=True,
        historical_preload_plan_and_payload_preserved=True,original_pt_load_extended=False,
        external_relocation_destinations_populated=False,kdata_used_as_guest_checkpoint=False,
        new_qemu_build=False,new_qemu_patch=False,new_sony_execution=False,private_msr_changes=False)
    with gzip.open(OUT/'preservation.json.gz','wt',encoding='utf-8') as f:json.dump(preservation,f,indent=2)
    write_json(OUT/'validation.json',dict(unit_tests=tests,new_unit_tests=35,unit_skips=0,unit_passed=True,
        authored_host_x86_vectors=15,independent_disassembly_windows=len(windows),
        independently_decoded_original_instructions=sum(w['instructions'] for w in windows),
        efi_descriptors=15,native_preliminary_intervals=2,conservative_vm_free_pages=28243,
        partial_vm_bytes_withheld=20480,external_rela_destinations_quarantined=14970,
        prior_mapped_pages_preserved=17614,new_lab_pages=10,unmapped_quarantine_pages=122,
        sony_initialization=15806,sony_first_handler=18,sony_nested_handler=18,sony_total_retired=15842,
        new_sony_retired=0,new_sony_execution=False,main_init_returned=False,sony_userspace=False,
        native_vm_consumption_of_512m_proven=False,handoff_byte_corrections=0,
        additional_native_efi_capacity_and_overflow_gate=True,known_vm_metadata_dry_run=True,
        historical_evidence_files_preserved=len(historical),originals_qemu_and_main_unchanged=True))
    files=sorted([p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']+[ROOT/p for p in SOURCES])
    write_json(OUT/'manifest.json',dict(schema='globe700-independent-efi-vm-evidence-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in files]))
    print(json.dumps(dict(unit_tests=tests,new_tests=35,authored_x86_vectors=15,
        historical_evidence_preserved=len(historical),manifest_files=len(files),new_sony_execution=False)))


if __name__=='__main__':main()
