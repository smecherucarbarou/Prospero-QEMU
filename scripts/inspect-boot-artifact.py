"""Read-only file profile; never decrypts, loads, executes or extracts payloads."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.binary_profile import profile_binary
from ps5lab.harness import write_json


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('input',type=Path)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--window-bytes',type=int,default=262144)
    p.add_argument('--zlib-probe-cap',type=int,default=256)
    a=p.parse_args();source=a.input.resolve(strict=True);out=a.output.resolve()
    if out==source or (out.exists() and out.samefile(source)):p.error('Report may not overwrite the input')
    if out.suffix.lower()!='.json':p.error('Output must be a separate JSON report')
    if out.exists():
        try:
            previous=json.loads(out.read_text(encoding='utf-8'))
            owned=previous.get('schema')=='ps5lab-readonly-binary-profile-v1' and Path(previous.get('path','')).resolve()==source
        except (ValueError,UnicodeError,AttributeError):owned=False
        if not owned:p.error('Refuse overwriting a file that is not this input\'s existing profile report')
    report=profile_binary(source,a.window_bytes,a.zlib_probe_cap)
    out.parent.mkdir(parents=True,exist_ok=True);write_json(out,report)
    print(json.dumps({k:report[k] for k in ('bytes','sha256','global_entropy_bits_per_byte',
        'window_entropy_min','window_entropy_max','header_format','verified_framed_streams',
        'standalone_elf_layout_verified','encryption_identified','boot_contract_verified')},indent=2))


if __name__=='__main__':main()
