"""Analyze the exact user-supplied 10.60 input without decrypting or executing."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.firmware_components import analyze_pup_components
from ps5lab.harness import ROOT,write_json

EXPECTED_SHA256='6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87'
EXPECTED_BYTES=1319685213


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--input',type=Path,default=ROOT/'firmware/1060/PS5UPDATE1.PUP.dec')
    p.add_argument('--output-root',type=Path,default=ROOT/'research/firmware-1060')
    p.add_argument('--report',type=Path,default=ROOT/'evidence/phase15/firmware-components.json')
    args=p.parse_args()
    source=args.input.resolve(strict=True);output=args.output_root.resolve();report=args.report.resolve()
    if source!= (ROOT/'firmware/1060/PS5UPDATE1.PUP.dec').resolve():p.error('Phase 15 uses the exact user-confirmed primary input')
    if output!= (ROOT/'research/firmware-1060').resolve():p.error('Use the isolated research/firmware-1060 directory')
    if report.is_relative_to(output) or not report.is_relative_to(ROOT/'evidence/phase15') or report.suffix!='.json':
        p.error('Use a separate JSON report under evidence/phase15')
    result=analyze_pup_components(source,output,EXPECTED_SHA256,EXPECTED_BYTES)
    report.parent.mkdir(parents=True,exist_ok=True);write_json(report,result)
    print(json.dumps({k:result[k] for k in ('input','extracted_files','extracted_bytes','format_counts',
        'errors','plaintext_kernel_found','standalone_plaintext_elfs','self_headers_readable',
        'boot_experiment_justified','decision')},indent=2))
    return 1 if result['errors'] else 0


if __name__=='__main__':sys.exit(main())
