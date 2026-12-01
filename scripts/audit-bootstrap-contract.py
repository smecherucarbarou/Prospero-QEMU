"""Offline Sony capture completeness/entry-contract audit; never starts QEMU."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.bootstrap_contract import audit_contract, ContractError
from ps5lab.harness import ROOT, write_json


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--capture',type=Path,default=ROOT/'research/kernel-1360/kernel-13.60-live.bin')
    p.add_argument('--metadata',type=Path,default=ROOT/'research/kernel-1360/kernel-13.60-live.bin.json')
    p.add_argument('--evidence',type=Path,default=ROOT/'evidence/phase12')
    p.add_argument('--output',type=Path,default=ROOT/'build/phase13/bootstrap-contract.json')
    p.add_argument('--require-authentic-ready',action='store_true',
                   help='Return 3 when the audit succeeds but authentic initialization is unsupported')
    a=p.parse_args()
    # This tool only writes a new report under owned output directories. It has
    # no repair/execute option and cannot overwrite input or archived evidence.
    output=a.output.resolve()
    if not any(output.is_relative_to(ROOT/folder) for folder in ('build/phase13','evidence/phase13')) or output.suffix!='.json':
        p.error('Output must be a JSON report under build/phase13/ or evidence/phase13/')
    if output in (a.capture.resolve(),a.metadata.resolve()) or output.is_relative_to(a.evidence.resolve()):
        p.error('Output may not overwrite audit inputs/evidence')
    try:
        result=audit_contract(a.capture,a.metadata,a.evidence)
    except (ContractError,ValueError,OSError,RuntimeError,KeyError) as exc:
        print(json.dumps(dict(integrity_verified=False,error=str(exc)),indent=2))
        return 2
    output.parent.mkdir(parents=True,exist_ok=True)
    write_json(output,result)
    print(json.dumps(dict(report=str(output),integrity_verified=True,
        ready_for_authentic_initialization=result['decision']['existing_capture_supports_authentic_independent_initialization'],
        decision=result['decision']['selected'],sony_executed=False,
        missing_pages=result['snapshot']['missing_pages_declared'],
        missing_page_index_basis=result['snapshot']['missing_index_basis'],
        verified_archive_files=result['integrity']['verified_files']),indent=2))
    return 3 if a.require_authentic_ready and not result['decision']['existing_capture_supports_authentic_independent_initialization'] else 0


if __name__=='__main__':sys.exit(main())
