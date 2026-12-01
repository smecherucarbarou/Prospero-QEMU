"""Revalidate baseline offline, preserve old artifacts, pack the new inventory."""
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

OUT=ROOT/'evidence/globe700-cpu-contract'
START='abe224964b596f5ceb6e6619f7e50b0786946ff5'
MAIN='613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8'
SOURCES=['ps5lab/msr_inventory.py','scripts/inventory-globe-msrs.py',
    'scripts/analyze-globe-private-contract.py','scripts/collect-globe-cpu-sources.py',
    'scripts/record-globe-cpu-contract.py','tests/test_msr_inventory.py',
    'docs/GLOBE_700_PRIVATE_CPU_CONTRACT.md']


def git(*args):
    return subprocess.check_output(['git',*args],cwd=ROOT)


def main():
    assert git('branch','--show-current').decode().strip()=='experimental/phase3-boot'
    assert git('rev-parse','main').decode().strip()==MAIN
    assert sha256(KERNEL)==EXPECTED
    assert sha256(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin')=='9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e'
    # No historical evidence is rewritten to publish this new verification.
    spec=importlib.util.spec_from_file_location('baseline_lbr',ROOT/'scripts/verify-globe-lbr.py')
    v=importlib.util.module_from_spec(spec);spec.loader.exec_module(v)
    baseline=dict(new_qemu_execution=False,own=v.own_guests(),profiles=v.profiles(),
        sony=v.verifier.verify_capture(v.OUT/'execution',native_fault=True,handler=True,previous_frontier=15806,legacy_lbr=True))
    write_json(OUT/'baseline-revalidation.json',baseline)
    preserved=[]
    for entry in git('ls-tree','-r','-z',START,'--','evidence').split(b'\0'):
        if not entry:continue
        metadata,name=entry.split(b'\t',1);blob=metadata.split()[2].decode();p=ROOT/name.decode()
        raw=p.read_bytes()
        assert hashlib.sha1(b'blob '+str(len(raw)).encode()+b'\0'+raw).hexdigest()==blob,str(p)
        preserved.append(dict(path=name.decode(),git_blob=blob,sha256=sha256(p)))
    provenance=json.loads((ROOT/'evidence/globe700-lbr/build-provenance.json').read_text())
    for name,expected in provenance['source_hashes'].items():
        assert sha256(ROOT/'third_party/qemu'/name)==expected,name
    assert sha256(ROOT/'build/globe-lbr/qemu-system-x86_64.exe')==provenance['tested_qemu_sha256']
    assert sha256(ROOT/'build/qemu-display/qemu-system-x86_64.exe')==provenance['historical_qemu_sha256']
    assert sha256(ROOT/'qemu-overlay/patches/0005-tcg-amd-legacy-lbr.patch')==provenance['patch_sha256']
    tests=(OUT/'tests.log').read_text(encoding='utf-8')
    count=int(re.search(r'^Ran (\d+) tests',tests,re.M)[1])
    assert re.search(r'^OK\s*$',tests,re.M) and not re.search(r'^FAILED|^OK \(',tests,re.M)
    audit=json.loads((OUT/'cpu-profile-audit.json').read_text())
    assert len(audit['original_sony_cpuid'])==9 and audit['total_retired']==15842
    private=json.loads((OUT/'private-contract.json').read_text())
    assert private['bank_read_sites']==384 and private['bank_write_sites']==24
    inventory=OUT/'msr-inventory.json';packed=inventory.with_suffix('.json.gz')
    if inventory.exists():
        raw=inventory.read_bytes();compressed=gzip.compress(raw,mtime=0)
        packed.write_bytes(compressed)
        assert gzip.decompress(packed.read_bytes())==raw
        # Only the newly authored task output is removed, after lossless packing.
        assert inventory.resolve().parent==OUT.resolve()
        inventory.unlink()
    inv=json.loads(gzip.decompress(packed.read_bytes()))
    assert inv['linear_msr_sites']==1477 and inv['unresolved_index_sites']==36
    executables=[dict(path=str(p.relative_to(ROOT)),sha256=sha256(p),bytes=p.stat().st_size)
                 for p in sorted((ROOT/'build').glob('*/qemu-system-x86_64.exe'))]
    write_json(OUT/'preservation.json',dict(start_commit=START,main=MAIN,original_kernel_sha256=EXPECTED,
        original_kdata_sha256=sha256(KERNEL.parent/'kdata_FFFFFFFF94AD0000.bin'),
        historical_evidence_files=len(preserved),historical_evidence=preserved,
        existing_qemu_build_provenance=provenance,existing_qemu_executables=executables,
        new_qemu_build=False,new_qemu_patch=False,new_sony_execution=False,
        relocation_destinations_extended=False,private_msr_semantics_invented=False,
        public_sources_fetched_as_text_only=True,source_scripts_executed_from_network=False))
    import capstone
    write_json(OUT/'validation.json',dict(unit_tests=count,unit_passed=True,unit_skips=0,
        capstone_version=capstone.__version__,python_version=sys.version,
        raw_opcode_candidates=inv['raw_opcode_candidates'],linear_sites=inv['linear_msr_sites'],
        constant_index_sites=inv['constant_index_sites'],unresolved_index_sites=inv['unresolved_index_sites'],
        inferred_regions=inv['inferred_regions'],independent_disassembler_sites=private['independent_disassembler']['sites_verified'],
        diagnostic_save_groups=48,conditional_restore_groups=3,restore_flag_direct_callers=2,
        original_sony_cpuid_instructions=9,authored_probe_cpuid_records=1184,
        own_lbr_history_checks=baseline['own']['history_checks'],own_diagnostic_operations=baseline['own']['diagnostic_operations'],
        sony_initialization=15806,sony_first_handler=18,sony_nested_handler=18,sony_total=15842,
        new_sony_instructions=0,private_faults_resolved=0,main_init_returned=False,sony_userspace=False))
    files=sorted([p for p in OUT.rglob('*') if p.is_file() and p.name!='manifest.json']+[ROOT/name for name in SOURCES])
    write_json(OUT/'manifest.json',dict(schema='globe700-cpu-contract-manifest-v1',start_commit=START,
        files=[dict(path=p.relative_to(ROOT).as_posix(),bytes=p.stat().st_size,sha256=sha256(p)) for p in files]))
    print(json.dumps(dict(preserved_evidence_files=len(preserved),unit_tests=count,
        original_files_and_main_unchanged=True,baseline_verified_offline=True,
        no_new_sony_execution=True,inventory_packed=True,manifest_files=len(files))))


if __name__=='__main__':main()
