"""Independent replay of raw RSP pairs, both hardware frames and handler writes."""
import importlib.util
import json
from pathlib import Path
import re
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.debugextn import HANDLER_CASES,decode_mailbox,validate_mailbox
from ps5lab.harness import ROOT,sha256,write_json

spec=importlib.util.spec_from_file_location('capture_verifier',ROOT/'scripts/verify-globe-preload.py')
verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
OUT=ROOT/'evidence/globe700-handler'


def main():
    suite=verifier.read_json(OUT/'diagnostic-suite.json');own=[]
    assert suite['passed'] and len(suite['cases'])==2
    for case in suite['cases']:
        directory=OUT/'diagnostics'/('EPYC-strict' if case['strict'] else 'EPYC-legacy')
        raw=(directory/'mailbox.bin').read_bytes();assert sha256(directory/'mailbox.bin')==case['mailbox_sha256']
        rows=decode_mailbox(raw,HANDLER_CASES);assert rows==case['rows']
        validate_mailbox(rows,case['strict'],case['own_read_rip'],case['own_write_rip'],HANDLER_CASES)
        trace=(directory/'qemu-trace.log').read_text()
        frames=[(int(e,16),int(ip,16)) for e,ip in re.findall(r'v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)',trace)]
        assert frames==[(0,row['fault_rip']) for row in rows if row['gp_count']]
        assert case['passed'] and not case['sony_bytes_loaded'] and case['sony_instructions_executed']==0
        own.append(dict(strict=case['strict'],operations=len(rows),gp_count=len(frames)))
    result=dict(schema='globe700-handler-validation-v1',new_qemu_execution=False,own_diagnostic_guests=own,
        sony=verifier.verify_capture(OUT/'execution',native_fault=True,previous_frontier=15806,handler=True),
        qemu_cpu_modified=False,synthetic_frame_injected=False,authentic_handoff_claimed=False)
    write_json(OUT/'validation.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':main()
