"""Run the independent mailbox fixture with the existing QEMU and experimental HV."""
import argparse
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.experimental_hv.evidence import pack
from ps5lab.experimental_hv.mailbox_controller import CASES, TMR_CASES, run
from ps5lab.globe_entry_probe import EXPECTED, KERNEL
from ps5lab.harness import sha256, write_json
from ps5lab.sony_msr_probe import QEMU


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--enable', action='store_true', help='Enable interception in the authored guest only')
    parser.add_argument('--execute', action='store_true')
    parser.add_argument('--tmr', action='store_true', help='Use the explicit laboratory TMR transaction profile')
    parser.add_argument('--case', choices=list(CASES)+list(TMR_CASES))
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    cases = TMR_CASES if args.tmr else CASES
    if args.case and args.case not in cases:
        parser.error('Select a case from the chosen profile')
    names = [args.case] if args.case else (list(cases) if args.enable else [next(iter(cases))])
    if not args.execute:
        print(json.dumps(dict(execution=False, enabled=args.enable, cases=names)))
        return 0

    kernel_hash, qemu_hash = sha256(KERNEL), sha256(QEMU)
    if kernel_hash != EXPECTED:
        raise ValueError('Original kernel hash differs from the recorded input')
    args.output.mkdir(parents=True, exist_ok=False)
    results = []
    for name in names:
        try:
            report = run(QEMU, name, enabled=args.enable, tmr=args.tmr)
            directory = Path(report['run_dir'])
            destination = args.output/name
            pack(directory, destination, compact_reports=True)
            evidence_hashes = {file: sha256(destination/file) for file in
                               ('report.json.gz', 'gdb-transcript.json.gz', 'qmp.json.gz', 'qemu-trace.log')
                               if (destination/file).is_file()}
            result = {key: report[key] for key in ('name', 'passed', 'error', 'run_dir', 'verification')
                      if key in report}
            result['evidence_sha256'] = evidence_hashes
        except Exception as exc:
            result = dict(name=name, passed=False, error=f'{type(exc).__name__}: {exc}')
        results.append(result)
        print(json.dumps(result), flush=True)

    kernel_unchanged, qemu_unchanged = sha256(KERNEL) == kernel_hash, sha256(QEMU) == qemu_hash
    passed = all(result['passed'] for result in results) and kernel_unchanged and qemu_unchanged
    write_json(args.output/'suite.json', dict(passed=passed, enabled=args.enable, cases=results,
        kernel_sha256=kernel_hash, kernel_unchanged=kernel_unchanged, qemu_sha256=qemu_hash,
        qemu_unchanged=qemu_unchanged, sony_execution_performed=False, native_instruction_credit=0))
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
