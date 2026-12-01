import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, write_json
from ps5lab.sony_experiment import build_loader, run_experiment

p=argparse.ArgumentParser(description='Authorized original-capture attempt; no patching, reconstruction or bypass')
p.add_argument('--mode',choices=('Reference','Custom'),default='Custom')
p.add_argument('--qemu',type=Path)
p.add_argument('--kernel',type=Path,default=ROOT/'research/kernel-1360/kernel-13.60-live.bin')
p.add_argument('--loader',type=Path)
p.add_argument('--authorization',type=Path,required=True)
p.add_argument('--timeout',type=int,default=10)
p.add_argument('--inspect-only',action='store_true')
p.add_argument('--bootstrap-trace',action='store_true',help='Passive per-instruction CPU trace and read-only GS producer observation')
a=p.parse_args()
if not 1<=a.timeout<=30:p.error('timeout must be 1..30 seconds')
qemu=a.qemu or ROOT/('build/qemu-display/qemu-system-x86_64.exe' if a.mode=='Custom' else 'build/qemu-upstream/qemu-system-x86_64.exe')
loader=a.loader or (build_loader() if a.mode=='Custom' else ROOT/'third_party/ps5-kernel-qemu/wp3_boot/trampoline.elf')
report=run_experiment(a.mode,qemu,a.kernel,loader,a.authorization,a.timeout,a.inspect_only,a.bootstrap_trace)
trace_ok=True
if a.bootstrap_trace and not a.inspect_only and not report.get('blocked'):
    from ps5lab.gs_bootstrap import analyze
    try:
        trace_ok=analyze(Path(report['run_dir']))['passed']
    except (ValueError,OSError,RuntimeError,KeyError) as exc:
        trace_ok=False
        report['bootstrap_trace_error']=str(exc)
    report['bootstrap_trace_verified']=trace_ok
    write_json(Path(report['run_dir'])/'report.json',report)
print(json.dumps({k:report.get(k) for k in ('run_dir','mode','qemu_started','sony_kernel_instructions_executed','stop_reason','blocked','observer_diagnostic','bootstrap_trace_verified','bootstrap_trace_error')},indent=2))
print('REPORT='+str(Path(report['run_dir'])/'report.json'))
sys.exit(2 if report.get('blocked') else 0 if trace_ok and (report['sony_kernel_instructions_executed'] or a.inspect_only) else 1)
