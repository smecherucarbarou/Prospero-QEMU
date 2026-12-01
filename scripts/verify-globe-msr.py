"""Offline verification of diagnostic MSR probes and one native Sony fault."""
import importlib.util
import json
from pathlib import Path
import re
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.debugextn import decode_mailbox,validate_mailbox,cpuid_contract
from ps5lab.harness import ROOT,sha256,write_json

spec=importlib.util.spec_from_file_location('preload_verifier',ROOT/'scripts/verify-globe-preload.py')
previous=importlib.util.module_from_spec(spec);spec.loader.exec_module(previous)
OUT=ROOT/'evidence/globe700-msr'


def main():
    suite=previous.read_json(OUT/'own-msr-suite.json');own=[]
    for case in suite['cases']:
        directory=OUT/(case['model']+('-strict' if case['strict'] else '-legacy'))
        raw=(directory/'mailbox.bin').read_bytes()
        assert sha256(directory/'mailbox.bin')==case['mailbox_sha256']
        rows=decode_mailbox(raw);assert rows==case['rows']
        validate_mailbox(rows,case['strict'],case['own_read_rip'],case['own_write_rip'])
        trace=(directory/'qemu-trace.log').read_text()
        frames=[(int(e,16),int(ip,16)) for e,ip in re.findall(r'v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)',trace)]
        assert frames==[(0,r['fault_rip']) for r in rows if r['gp_count']]
        assert case['passed'] and case['gp_frames_match'] and case['qemu_exit_code']==0
        assert not case['sony_bytes_loaded'] and case['sony_instructions_executed']==0
        own.append(dict(model=case['model'],strict=case['strict'],verified_operations=len(rows),gp_count=len(frames)))
    assert len(own)==4
    profile=previous.read_json(ROOT/'evidence/globe700-preload/cpuid-hypervisor-profile.json')
    assert cpuid_contract(profile)==suite['cpuid']
    sony=previous.verify_capture(OUT/'sony-fault',native_fault=True,previous_frontier=15806)
    result=dict(schema='globe700-debugextn-validation-v1',new_qemu_execution=False,own_diagnostics=own,
        current_cpu_contract=suite['cpuid'],sony_capture=sony,qemu_cpu_behavior_modified=False,
        authentic_sony_bit_zero_contract_recovered=False)
    write_json(OUT/'validation.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':main()
