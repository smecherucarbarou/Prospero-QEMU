"""Replay an existing native or authored capture; never launches a CPU."""
import argparse
import gzip
import importlib.util
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.vmmcall_hle_verify import verify_capture

p=argparse.ArgumentParser();p.add_argument('directory',type=Path);p.add_argument('--native',action='store_true');args=p.parse_args()
if args.native:
    path=ROOT/'scripts/verify-mpbs-lab.py';spec=importlib.util.spec_from_file_location('native_replay',path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    proof=module.verify_capture(args.directory)
    summary_path=args.directory/'summary.json'
    summary=json.loads(summary_path.read_text());summary['independent_verification_passed']=proof['passed']
    summary['pmap_returned']=proof['pmap_returned'];summary['verification_replayed_offline']=True
    write_json(summary_path,summary)
    source_paths=['scripts/verify-mpbs-lab.py','ps5lab/vmmcall_verify.py','ps5lab/vmmcall_hle.py']
else:
    proof=verify_capture(args.directory);write_json(args.directory/'independent-verification.json',proof)
    source_paths=['ps5lab/vmmcall_hle_verify.py','ps5lab/x86_effects.py']
write_json(args.directory/'offline-verifier-sources.json',dict(new_cpu_execution=False,
    source_sha256={path:sha256(ROOT/path) for path in source_paths}))
(args.directory/'offline-verifier-source.json.gz').write_bytes(gzip.compress(json.dumps(
    {path:(ROOT/path).read_text() for path in source_paths}).encode(),mtime=0))
print(json.dumps(dict(passed=proof['passed'],new_cpu_execution=False)))
