#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run every test that needs neither proprietary firmware nor guest execution.

  run-tests.py [--qemu EXE] [--no-qemu] [--vulkan] [--qemu-img EXE]
               [--report FILE.json] [NAME_SUBSTRING ...]

With an emulator binary, the device tests drive the models over QEMU's qtest
protocol with the virtual CPUs stopped.  Tests that execute guest code, even the
small authored programs in prospero/tests/guest, are never started here; they
are reported as excluded.  Exit status is 1 if any test fails.
"""
import argparse
import collections
import json
import os
import sys
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

# Test ID prefixes (below prospero.tests) whose body starts a running vCPU.
GUEST = (
    'test_openfw_nand_guest.',
    'test_opengnm_gnm_reference.',
    'test_opengnmdriversys.',
    'test_paging_lifetime.',
    'test_postexec_faults.',
    'test_platform.KernelBootTests.',
    'test_platform.PlatformTests.test_hypervisor_calls_psp_mailbox_and_unknown_contract',
    'test_platform.PlatformTests.test_stock_pc_machine_unchanged',
    'test_platform.PlatformTests.test_monitor_image_signature_reports_translated_address',
    'test_platform.PlatformTests.test_amd_intpend_msr_reads_zero_without_gp',
    'test_platform.PlatformTests.test_monitor_memory_values_are_bounded_and_do_not_change_execution',
)
# Inputs that would enable firmware boots or change what the suite measures.
CLEARED = ('PROSPERO_KERNEL', 'PROSPERO_BOOT_TEST', 'PROSPERO_GNM_REFERENCE', 'PROSPERO_QEMU',
           'PROSPERO_VULKAN_TEST', 'PROSPERO_GPU_BACKEND', 'PROSPERO_GPU_THREAD', 'PROSPERO_VK_DRAW')


def flatten(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from flatten(item)
        else:
            yield item


class Result(unittest.TextTestResult):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.records = {}

    def startTest(self, test):
        super().startTest(test)
        self.began = time.monotonic()
        self.records[test.id()] = dict(outcome='pass')

    def stopTest(self, test):
        self.records[test.id()]['seconds'] = round(time.monotonic() - self.began, 3)
        super().stopTest(test)

    def note(self, test, outcome, detail):
        self.records.setdefault(test.id(), {}).update(outcome=outcome, detail=detail)

    def addSkip(self, test, reason):
        super().addSkip(test, reason)
        self.note(test, 'skip', reason)

    def addFailure(self, test, err):
        super().addFailure(test, err)
        self.note(test, 'fail', str(err[1])[:2000])

    def addError(self, test, err):
        super().addError(test, err)
        self.note(test, 'error', f'{err[0].__name__}: {err[1]}'[:2000])

    def addSubTest(self, test, subtest, err):
        super().addSubTest(test, subtest, err)
        if err is not None:
            self.note(test, 'fail', f'{subtest}: {err[1]}'[:2000])


def no_guest(*_args, **_kwargs):
    raise AssertionError('run-tests.py must not execute a guest; add this test to GUEST')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('names', nargs='*', help='run only test IDs that contain one of these')
    p.add_argument('--qemu', type=Path, help='default: build/prospero-qemu/out')
    p.add_argument('--no-qemu', action='store_true', help='host-side tests only')
    p.add_argument('--vulkan', action='store_true', help='also run the host Vulkan tests')
    p.add_argument('--qemu-img', type=Path, help='enables the managed-overlay migration test')
    p.add_argument('--report', type=Path, help='write one JSON record per test')
    a = p.parse_args()

    for name in CLEARED:
        os.environ.pop(name, None)
    if a.no_qemu:
        print('host-side tests only: every test that needs the emulator is skipped')
    else:
        exe = 'qemu-system-x86_64' + ('.exe' if os.name == 'nt' else '')
        qemu = (a.qemu or ROOT / 'build/prospero-qemu/out' / exe).resolve()
        if not qemu.is_file():
            p.error(f'no emulator at {qemu}; build it or pass --no-qemu')
        os.environ['PROSPERO_QEMU'] = str(qemu)
    if a.vulkan:
        os.environ['PROSPERO_VULKAN_TEST'] = '1'
    if a.qemu_img:
        os.environ['PROSPERO_QEMU_IMG'] = str(a.qemu_img.resolve())

    loader = unittest.TestLoader()
    tests = [*flatten(loader.discover(str(ROOT / 'prospero/tests'), top_level_dir=str(ROOT))),
             *flatten(loader.discover(str(ROOT / 'tests'), top_level_dir=str(ROOT / 'tests')))]
    if a.names:
        tests = [t for t in tests if any(n in t.id() for n in a.names)]
    guest, run = [], []
    for test in tests:
        if a.no_qemu and '.test_mp4_a53io.' in test.id():
            test.setUp = lambda t=test: t.skipTest('PROSPERO_QEMU not set')  # would use a default build
        (guest if test.id().removeprefix('prospero.tests.').startswith(GUEST) else run).append(test)
    from prospero.tests import test_platform
    test_platform.Guest.run_until_stopped = no_guest

    result = unittest.TextTestRunner(resultclass=Result, verbosity=2).run(unittest.TestSuite(run))
    for test in guest:
        result.records[test.id()] = dict(outcome='excluded', detail='executes guest code')
    counts = collections.Counter(r['outcome'] for r in result.records.values())
    print('\n' + ', '.join(f'{k}: {counts[k]}' for k in ('pass', 'fail', 'error', 'skip', 'excluded')))
    if a.report:
        a.report.write_text(json.dumps(dict(sorted(result.records.items())), indent=1) + '\n', encoding='utf-8')
    return 0 if result.wasSuccessful() else 1


if __name__ == '__main__':
    sys.exit(main())
