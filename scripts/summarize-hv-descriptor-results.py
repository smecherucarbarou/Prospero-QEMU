"""Summarize real captures and preserve explicit reference-image comparisons."""
import json
import re
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.sony_msr_probe import QEMU
from ps5lab.experimental_hv.descriptor_verify import verify_descriptor_capture

p=ROOT/'evidence/experimental-hv-descriptor';comparison={}
for family,reference in [('hv','experimental-hv/matrix-validated'),('hle','experimental-hv/hle-reference')]:
    suite=json.loads((p/(family+'-reference')/'suite.json').read_text());assert suite['passed']
    rows=[]
    for r in suite['cases']:
        old=json.loads((ROOT/'evidence'/reference/r['name']/'report.json').read_text())
        rows.append(dict(name=r['name'],previous=old['manifest']['image_sha256'],current=r['manifest']['image_sha256'],
                         identical=r['manifest']['image_sha256']==old['manifest']['image_sha256']))
    comparison[family]=rows
comparison['all_identical']=all(r['identical'] for rows in comparison.values() for r in rows)
assert comparison['all_identical'];write_json(p/'reference-byte-comparison.json',comparison)
suite=json.loads((p/'matrix-validated/suite.json').read_text());assert suite['passed']
verified={r['name']:verify_descriptor_capture(p/'matrix-validated'/r['name']) for r in suite['cases']}
disabled=verify_descriptor_capture(p/'default-off-validated/default-off')
result=dict(schema='experimental-descriptor-results-v1',passed=all(v['passed'] for v in verified.values()) and disabled['passed'],
    executable_descriptor_cases=len(verified),descriptor_vmexit_calls=sum(v['calls'] for v in verified.values()),
    descriptor_cases=verified,default_off=disabled,reference_hv_cases=len(comparison['hv']),reference_hle_cases=len(comparison['hle']),
    reference_images_identical=comparison['all_identical'],determinism=suite['determinism'],
    original_elf_sha256=sha256(KERNEL),original_elf_unchanged=sha256(KERNEL)==EXPECTED,qemu_sha256=sha256(QEMU),
    sony_selector_14_supported=False,sony_selector_15_supported=False,sony_execution_advanced=False,native_pmap_returned=False,
    next_sony_rip='0xffffffff80dc24df',blocker='Unsupported authentic VMMCALL 0x14 platform contract; lab backend is not connected to Sony execution',
    sony_instruction_credit=0,historical_counts=dict(highest_independently_verified_subset_one_run=72372,
        continuous_replay_baseline_separate_run=72356,note='Historical retained results; no new Sony run or count aggregation'))
log=p/'full-regression-qemu.log'
if log.exists():
    raw=log.read_bytes();text=raw.decode('utf-16') if raw.startswith((b'\xff\xfe',b'\xfe\xff')) else raw.decode('utf-8-sig')
    match=re.search(r'Ran (\d+) tests in ([0-9.]+)s',text)
    assert match and re.search(r'^OK\s*$',text,re.M) and not re.search(r'^FAILED',text,re.M)
    result['full_regression']=dict(tests=int(match[1]),seconds=float(match[2]),passed=True,log=str(log.relative_to(ROOT)),sha256=sha256(log))
write_json(p/'results.json',result)
print(json.dumps({k:result[k] for k in ('passed','executable_descriptor_cases','descriptor_vmexit_calls','reference_hv_cases','reference_hle_cases','reference_images_identical')}))
