import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.privilege import build_privilege, run_privilege
from ps5lab.harness import ROOT, write_json

p = argparse.ArgumentParser()
p.add_argument('--qemu', default='build/qemu-display/qemu-system-x86_64.exe')
p.add_argument('--upstream')
p.add_argument('--label', default='custom')
p.add_argument('--single', action='store_true')
a = p.parse_args()
output = build_privilege()
cases = [run_privilege(a.qemu, a.label, 'single' if a.single else 'multi', output)]
if a.upstream:
    cases.append(run_privilege(a.upstream, 'upstream', 'multi', output))
result = dict(passed=all(c['passed'] for c in cases), cases=cases)
write_json(ROOT/f'build/phase9-{a.label}.json', result)
print(json.dumps(dict(passed=result['passed'], cases=[dict(run_dir=c['run_dir'], passed=c['passed'],
    error=c.get('error'), failed=[k for k,v in c.get('validation', {}).get('checks', {}).items() if not v]) for c in cases]), indent=2))
sys.exit(0 if result['passed'] else 1)
