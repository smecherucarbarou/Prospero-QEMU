#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and run the Prospero C unit tests against an existing QEMU build.

  run-unit-tests.py [--build DIR] [--work DIR] [NAME ...]

The tests in prospero/qemu/tree/tests/unit are not registered with meson.  They
are compiled here with the flags ninja recorded for the device models; a test
that needs the device models is linked with every object of the emulator except
its main().  No virtual machine is created.  Exit status is 1 on any failure.
"""
import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEV = 'hw_i386_prospero_'
LIB = 'libqemu-x86_64-softmmu.a.p/'
# name: (device objects to link, or None for the emulator; objects the test itself #includes)
TESTS = {
    'test-prospero-rdna': (('rdna_ir', 'rdna_spirv'), ()),
    'test-prospero-shader': (None, ('gpu_shader',)),
    'test-prospero-acv': (('acv_wave', 'acv_vec', 'acv_fast', 'rdna_ir'), ()),
    'test-prospero-tess': (('gpu_tess',), ()),
    'test-prospero-gpu-cp': (None, ()),
    'test-prospero-vk-loss': (None, ('gpu_vk_draw',)),
    'test-prospero-vk-cache': (None, ('gpu_vulkan',)),
    'test-prospero-dualsense': (('prospero_pad',), ()),
    'test-prospero-surface': (('rdna_ir',), ()),
    'test-prospero-pipeline-key': (('gpu_vk_pipeline_key',), ()),
    'test-prospero-dirty': ((), ()),
}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('names', nargs='*', help=f'default: {" ".join(TESTS)}')
    p.add_argument('--build', type=Path, default=ROOT / 'build/prospero-qemu/out')
    p.add_argument('--work', type=Path, default=ROOT / 'build/unit-tests', help='where test programs are built')
    p.add_argument('--msys2', default=r'C:\msys64', help='Windows only')
    a = p.parse_args()
    if unknown := set(a.names) - set(TESTS):
        p.error(f'unknown test: {", ".join(sorted(unknown))}')
    out, work = a.build.resolve(), a.work.resolve()
    if not (out / 'compile_commands.json').is_file():
        p.error(f'no QEMU build in {out}; run scripts/build.ps1 first')
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    if os.name == 'nt':
        env['PATH'] = str(Path(a.msys2, 'ucrt64', 'bin')) + ';' + env['PATH']
    cc = shutil.which('cc', path=env['PATH'])
    if not cc:
        p.error('cc not found')

    exe = '.exe' if (out / 'qemu-system-x86_64.exe').is_file() else ''
    commands = json.loads((out / 'compile_commands.json').read_text(encoding='utf-8'))
    flags = shlex.split(next(c['command'] for c in commands if c['file'].endswith('/prospero/gpu_vulkan.c')))[1:]
    flags = flags[:flags.index('-MD')]
    obj = next(c['output'] for c in commands if c['file'].endswith('/prospero/gpu_vulkan.c')).rpartition('.')[2]
    # The link edge of the emulator: "build EXE: RULE INPUTS | IMPLICIT" plus indented variables.
    ninja = (out / 'build.ninja').read_text(encoding='utf-8')
    edge = re.search(rf'^build qemu-system-x86_64{re.escape(exe)}: \S+ (.*)\n((?: .*\n)+)', ninja, re.M)
    inputs = [w.replace('$:', ':') for w in re.split(r' \|\|? ', edge[1])[0].split()]
    link_args = shlex.split(re.search(r'^ LINK_ARGS = (.*)$', edge[2], re.M)[1].replace('$:', ':'))

    failed = []
    stub_c = work / 'qemu_main_stub.c'
    stub_obj = work / f'qemu_main_stub.{obj}'
    stub_c.write_text('int (*qemu_main)(void);\n', encoding='utf-8')
    if subprocess.run([cc, '-m64', '-c', str(stub_c), '-o', str(stub_obj)], cwd=out, env=env).returncode != 0:
        return 1
    for name in a.names or TESTS:
        devices, included = TESTS[name]
        print(f'== {name}', flush=True)
        test_obj, program = work / f'{name}.{obj}', work / (name + exe)
        source = ROOT / 'prospero/qemu/tree/tests/unit' / f'{name}.c'
        steps = [[*flags, '-Wno-missing-prototypes', f'-I{out.parent}/src/tests/unit', '-c', str(source),
                  '-o', str(test_obj)]]
        if devices is None:
            skip = {f'{LIB}{DEV}{d}.c.{obj}' for d in included}
            objects = [stub_obj.as_posix()] + [i for i in inputs if i not in skip and 'system_main.c' not in i]
        else:
            objects = [f'{LIB}{DEV}{d}.c.{obj}' for d in devices]
        response = work / f'{name}.rsp'
        words = ['-m64', '-o', program.as_posix(), test_obj.as_posix(), *objects, *link_args]
        response.write_text('\n'.join(f'"{w}"' for w in words), encoding='utf-8')
        steps.append([f'@{response}'])
        ok = all(subprocess.run([cc, *s], cwd=out, env=env).returncode == 0 for s in steps)
        if not ok or subprocess.run([str(program)], cwd=work, env=env).returncode:
            failed.append(name)
    print('FAILED: ' + ', '.join(failed) if failed else 'all C unit tests passed')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
