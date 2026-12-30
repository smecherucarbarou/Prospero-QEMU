#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline checks for the native Linux x86-64 TCG build. Never runs QEMU."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def query(*args):
    try:
        return subprocess.check_output(
            args, text=True, timeout=10, stderr=subprocess.DEVNULL,
            env=dict(os.environ, GIT_NO_LAZY_FETCH='1', GIT_TERMINAL_PROMPT='0')
        ).strip()
    except (OSError, subprocess.SubprocessError):
        return None


def sources(root, data, upstream):
    lock = json.loads((root / 'tools.lock.json').read_text(encoding='utf-8'))
    patches = [s for s in (root / 'prospero/qemu/series').read_text().splitlines()
               if s and not s.startswith('#')]
    if not patches:
        yield 'Empty Prospero patch series'
    for path in [*patches, 'scripts/build-prospero-qemu.sh',
                 'prospero/qemu/tree/hw/i386/prospero/machine.c']:
        if not (root / path).is_file():
            yield f'Missing {path}'
    for name in ('setuptools', 'wheel'):
        wheel = data / lock[name]['path']
        if not wheel.is_file() or hashlib.sha256(wheel.read_bytes()).hexdigest() != lock[name]['sha256']:
            yield f'Missing or mismatched wheel {wheel}'
    for rel in ('dtc/libfdt/fdt.c', 'dtc/meson.build', 'keycodemapdb/data/keymaps.csv',
                'keycodemapdb/tools/keymap-gen'):
        if not (upstream / 'subprojects' / rel).is_file():
            yield f'Missing subproject input {rel}'
    git = os.environ.get('GIT') or 'git'
    if not shutil.which(git):
        yield f'Cannot check pinned revisions without {git}'
        return
    for name in ('qemu', 'dtc', 'keycodemapdb'):
        repo = upstream if name == 'qemu' else upstream / 'subprojects' / name
        rev = '98b060d' if name == 'qemu' else 'HEAD'
        if query(git, '-C', str(repo), 'rev-parse', '--verify', rev + '^{commit}') != lock[name]['commit']:
            yield f'Cannot verify {name} {rev} against tools.lock.json in {repo}'


def host(interactive):
    if platform.system() != 'Linux':
        yield 'Host checks require Linux. Use sources to check the local inputs on other systems.'
        return
    if platform.machine().lower() not in ('x86_64', 'amd64'):
        yield 'This profile targets x86-64 Linux'
    if sys.version_info < (3, 12):
        yield 'Use Python 3.12+ for the workspace scripts'
    if not importlib.util.find_spec('venv') or not any(
            importlib.util.find_spec(m) for m in ('pip', 'ensurepip')):
        yield 'Python needs venv and either pip or ensurepip'
    for tool in 'bash tar sha256sum patch tr sed make ninja pkg-config'.split():
        if not shutil.which(tool):
            yield f'Missing build tool {tool}'
    if not any(map(shutil.which, ('cc', 'gcc', 'clang'))):
        yield 'Missing C compiler'
    packages = ['glib-2.0 >= 2.66', 'gmodule-no-export-2.0 >= 2.66', 'zlib']
    if interactive:
        packages += ['sdl2', 'pixman-1 >= 0.21.8']
        if '--with-python' not in (query('gdb', '--configuration') or ''):
            yield 'Cannot verify Python-enabled GDB for the interactive runner'
    if shutil.which('pkg-config'):
        for package in packages:
            if query('pkg-config', '--exists', package) is None:
                yield f'pkg-config cannot resolve {package}'


def artifacts(build, interactive):
    """Check selected generated headers and ELF identification without loading code."""
    out = build / 'out'
    features = [('x86_64-softmmu-config-devices.h', 'PROSPERO'),
                ('x86_64-softmmu-config-target.h', 'TCG')]
    if interactive:
        features.append(('config-host.h', 'SDL'))
    for filename, feature in features:
        path = out / filename
        if not path.is_file() or not re.search(
                rf'^#define CONFIG_{feature}(?:[ \t]+1)?$', path.read_text(), re.M):
            yield f'Missing CONFIG_{feature} in {path}'
    img = build / 'tools/qemu-img'
    if not img.is_file() and (out / 'qemu-img').is_file():
        img = out / 'qemu-img'
    for path in (out / 'qemu-system-x86_64', out / 'contrib/plugins/libprospero-mon.so', img):
        if not path.is_file():
            yield f'Missing {path}'
            continue
        with path.open('rb') as binary:
            header = binary.read(64)
        allowed_types = (3,) if path.suffix == '.so' else (2, 3)
        if (len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01'
                or header[18:20] != b'\x3e\x00'
                or int.from_bytes(header[16:18], 'little') not in allowed_types):
            yield f'Unexpected x86-64 ELF header in {path}'
        elif path.suffix != '.so' and platform.system() == 'Linux' and not os.access(path, os.X_OK):
            yield f'Not executable: {path}'


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=('sources', 'host', 'artifacts'))
    parser.add_argument('--build-dir', type=Path, help='Linux output root containing out/ and tools/')
    parser.add_argument('--interactive', action='store_true', help='include SDL display requirements')
    args = parser.parse_args(argv)
    if (args.stage == 'artifacts') != bool(args.build_dir):
        parser.error('--build-dir applies to artifacts and is required there')
    if args.interactive and args.stage == 'sources':
        parser.error('--interactive applies to host and artifacts')
    data = Path(os.environ.get('PROSPERO_DATA_ROOT') or ROOT)
    upstream = Path(os.environ.get('QEMU_UPSTREAM') or data / 'third_party/qemu')
    errors = []
    try:
        if args.stage == 'artifacts':
            errors.extend(artifacts(args.build_dir, args.interactive))
        else:
            errors.extend(sources(ROOT, data, upstream))
            if args.stage == 'host':
                errors.extend(host(args.interactive))
    except (OSError, KeyError, ValueError, TypeError) as exc:
        errors.append(str(exc))
    print(json.dumps(dict(stage=args.stage, interactive=args.interactive,
                          checks_passed=not errors, errors=errors,
                          boot_tested=False), indent=2))
    return int(bool(errors))


if __name__ == '__main__':
    sys.exit(main())
