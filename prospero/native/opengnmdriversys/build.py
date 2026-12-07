#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the independent freestanding encoder archive; no staging or execution."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', required=True, type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    archive = args.out / 'libOpenGnmDriverSys.a'
    objects = []
    for name in ('sdma', 'gnm'):
        obj = args.out / (name + '.o')
        subprocess.run([shutil.which('clang') or 'clang', '--target=x86_64-elf',
            '-O2', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fPIC',
            '-Wall', '-Wextra', '-Werror', '-I', str(HERE / 'include'),
            '-c', str(HERE / ('src/' + name + '.c')), '-o', str(obj)], check=True)
        objects.append(str(obj))
    subprocess.run([shutil.which('llvm-ar') or 'llvm-ar', 'rcs', str(archive), *objects], check=True)
    report = dict(artifact=str(archive.resolve()), sha256=hashlib.sha256(archive.read_bytes()).hexdigest(),
                  target='x86_64-elf', native_service_registration='unimplemented',
                  sony_abi_compatibility='selected 07.00 Gnm CPU command-builder contracts; '
                      'module lifecycle, submission and Agc ABI unverified')
    (args.out / 'build.json').write_text(json.dumps(report, indent=2))
    print(json.dumps(report))


if __name__ == '__main__':
    main()
