"""Recompute the supplied PUP extraction and compare the full inventory."""
import hashlib
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.firmware_components import analyze_pup_components,file_hash
from ps5lab.harness import ROOT,write_json


def canonical(value):return hashlib.sha256(json.dumps(value,sort_keys=True).encode()).hexdigest()


def main():
    path=ROOT/'evidence/phase15/firmware-components.json'
    first=json.loads(path.read_text(encoding='utf-8'))
    second=analyze_pup_components(ROOT/'firmware/1060/PS5UPDATE1.PUP.dec',ROOT/'research/firmware-1060',
        '6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87',1319685213)
    result=dict(identical_reports=first==second,first_report_sha256=file_hash(path),
        first_canonical_sha256=canonical(first),second_canonical_sha256=canonical(second),
        files_verified=second['extracted_files'],source_sha256=second['input']['sha256_after'],
        destination_files_overwritten=False,sony_execution_performed=False)
    write_json(ROOT/'build/phase15-determinism.json',result)
    if not result['identical_reports']:raise ValueError('Recomputed inventory differs; review both analysis runs')
    print(json.dumps(result,indent=2))


if __name__=='__main__':main()
