import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.integration import audit_inputs, build_integration, run_integration, run_launcher_ab
from ps5lab.harness import ROOT, write_json

p = argparse.ArgumentParser(description='Read-only reference audit and original boot-dependency experiments')
p.add_argument('--qemu', default='build/qemu-display/qemu-system-x86_64.exe')
p.add_argument('--one', action='store_true')
a = p.parse_args()
before = audit_inputs()
write_json(ROOT/'build/phase10-audit.json', before)
output, profile, images, build = build_integration()
cases = [run_integration(a.qemu, output, profile, images, build, True, 'legacy-tsc'),
         run_integration(a.qemu, output, profile, images, build, False, 'corrected-tsc')]
if not a.one:
    output, profile, images, build = build_integration(mode=1)
    cases += [run_integration(a.qemu, output, profile, images, build, True, 'legacy-unsupported'),
              run_integration(a.qemu, output, profile, images, build, False, 'strict-unsupported')]
    output, profile, images, build = build_integration(dmap_gib=1)
    cases += [run_integration(a.qemu, output, profile, images, build, False, 'dmap-1g')]
cli_cases = [] if a.one else run_launcher_ab(a.qemu)
after = audit_inputs()
unchanged = before == after
result = dict(passed=unchanged and all(c['passed'] for c in cases+cli_cases), reference_unchanged=unchanged, cases=cases, cli_cases=cli_cases)
write_json(ROOT/'build/phase10-integration-suite.json', result)
print(json.dumps(dict(passed=result['passed'], reference_unchanged=unchanged,
    actual_cli_ab=[dict(run_dir=c['run_dir'], passed=c['passed'], legacy=c['legacy']) for c in cli_cases],
    cases=[dict(run_dir=c['run_dir'], passed=c['passed'], error=c.get('error'),
                failed=[k for k,v in c.get('validation',{}).get('checks',{}).items() if not v]) for c in cases]), indent=2))
sys.exit(0 if result['passed'] else 1)
