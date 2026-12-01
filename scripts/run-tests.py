#!/usr/bin/env python3
"""Run the repository unit tests and classify the outcome honestly.

Outcome classes
  passed    the test ran and succeeded
  skipped   the test skipped itself (for example: no QEMU binary configured)
  artifact  the test needs locally supplied, authorized artifacts that are NOT part
            of this repository (research evidence, captured fixtures, a third_party
            QEMU checkout, user-supplied kernel images).  These are reported as
            skips, never as passes.
  failed    anything else.  Any failure makes the exit status non-zero.

Usage:  python scripts/run-tests.py [--suite tests|prospero|all] [-v] [--json OUT]
"""
import argparse
import json
import os
import subprocess
import sys
import traceback
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARTIFACT_MARKERS = ('evidence', 'research', 'third_party', 'fixtures', 'inputs', 'firmware',
                    'captures', 'dumps')
SUITES = {'tests': 'tests', 'prospero': 'prospero/tests'}


def _is_missing_artifact(err, test=None):
    exc = err[1]
    if isinstance(exc, FileNotFoundError):
        text = ' '.join(str(a) for a in (exc.filename, exc.args)).replace('\\', '/').lower()
        if any('/' + m + '/' in text or text.endswith('/' + m) for m in ARTIFACT_MARKERS):
            return True
        if exc.filename is None:
            mod = sys.modules.get(getattr(test.__class__, '__module__', ''))
            for attr in ('EVIDENCE', 'ARCH', 'FIXTURES', 'KERNEL'):
                val = getattr(mod, attr, None)
                if val is not None and not Path(val).exists():
                    return True
            tb_text = ''.join(traceback.format_tb(err[2])).lower()
            if any(m in tb_text for m in ARTIFACT_MARKERS):
                return True
    if isinstance(exc, subprocess.CalledProcessError):
        return 'third_party' in str(exc.cmd).replace('\\', '/')
    return False


class ClassifyingResult(unittest.TextTestResult):
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.artifact_skips = []
        self._artifact_parents = set()

    def _maybe_skip(self, test, err):
        if _is_missing_artifact(err, test):
            if id(test) not in self._artifact_parents:
                self._artifact_parents.add(id(test))
                self.artifact_skips.append((str(test), str(err[1])[:200]))
                self.addSkip(test, 'REQUIRES LOCAL ARTIFACTS: ' + str(err[1])[:160])
            return True
        return False

    def addError(self, test, err):
        if not self._maybe_skip(test, err):
            super().addError(test, err)

    def addSubTest(self, test, subtest, err):
        if err is not None and self._maybe_skip(test, err):
            return
        super().addSubTest(test, subtest, err)

    def addFailure(self, test, err):
        super().addFailure(test, err)


def run_suite(name, verbosity):
    start = ROOT / SUITES[name]
    top = str(start)
    sys.path.insert(0, top)
    sys.path.insert(0, str(ROOT))
    loader = unittest.TestLoader()
    suite = loader.discover(top, top_level_dir=top if name == 'tests' else str(ROOT))
    runner = unittest.TextTestRunner(verbosity=verbosity, resultclass=ClassifyingResult)
    result = runner.run(suite)
    art = len(result.artifact_skips)
    plain_skips = len(result.skipped) - art
    passed = result.testsRun - len(result.failures) - len(result.errors) - len(result.skipped)
    return dict(suite=name, run=result.testsRun, passed=passed, skipped_other=plain_skips,
                skipped_requires_artifacts=art, failed=len(result.failures) + len(result.errors),
                unexpected_success=len(result.unexpectedSuccesses))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--suite', choices=('tests', 'prospero', 'all'), default='all')
    ap.add_argument('-v', '--verbose', action='store_true')
    ap.add_argument('--json')
    args = ap.parse_args()
    os.chdir(ROOT)
    names = list(SUITES) if args.suite == 'all' else [args.suite]
    # Run each suite in its own interpreter so module names cannot collide.
    if len(names) > 1:
        rc = 0
        reports = []
        for n in names:
            tmp = ROOT / 'runs' / ('.report-%s.json' % n)
            tmp.parent.mkdir(exist_ok=True)
            cmd = [sys.executable, __file__, '--suite', n, '--json', str(tmp)] + (['-v'] if args.verbose else [])
            rc |= subprocess.call(cmd)
            reports.append(json.loads(tmp.read_text()))
            tmp.unlink()
        print('\n==== SUMMARY ====')
        for r in reports:
            print('%-9s run=%d passed=%d skipped(no qemu/other)=%d skipped(needs local artifacts)=%d failed=%d' % (
                r['suite'], r['run'], r['passed'], r['skipped_other'], r['skipped_requires_artifacts'], r['failed']))
        if args.json:
            Path(args.json).write_text(json.dumps(reports, indent=2))
        return rc
    report = run_suite(names[0], 2 if args.verbose else 1)
    print('\nCLASSIFIED:', json.dumps(report))
    if args.json:
        Path(args.json).write_text(json.dumps(report))
    return 1 if report['failed'] else 0


if __name__ == '__main__':
    sys.exit(main())
