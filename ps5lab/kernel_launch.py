"""Shared reviewed-input preflight and the tested experimental CPU policy."""
import json
from pathlib import Path
import re
import shutil

from .harness import sha256


def kernel_cpu_argument():
    # These opt-ins already exist in our QEMU. Omitting them selects upstream
    # legacy zero/ignore MSR behavior and loses coherent architectural TSC writes.
    return 'EPYC,x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on'


def validate_input_record(path, images):
    record = json.loads(Path(path).read_text(encoding='utf-8-sig'))
    if (not isinstance(record, dict) or record.get('execution_authorized') is not True or
            not isinstance(record.get('permitted_use'), str) or not record['permitted_use'].strip()):
        raise ValueError('An explicit artifact-specific permitted-use record is required')
    for role, image in images.items():
        artifacts = record.get('artifacts', {})
        if not isinstance(artifacts, dict):
            raise ValueError('Invalid artifact provenance record')
        entry = artifacts.get(role, {})
        if (not isinstance(entry, dict) or not isinstance(entry.get('provenance'), str) or not entry['provenance'].strip() or
                not re.fullmatch('[0-9a-f]{64}', entry.get('sha256', '')) or
                entry['sha256'] != sha256(image)):
            raise ValueError(f'Unverified provenance/integrity for {role}')
    return record


def snapshot_inputs(images, hashes, run):
    paths = {}
    for role, path in images.items():
        target = Path(run)/f'{role}.bin'
        if target.exists() or target.resolve() == Path(path).resolve():
            raise ValueError('Private snapshot must not overwrite any existing input')
        shutil.copyfile(path, target)
        if sha256(target) != hashes[role]:
            raise ValueError(f'Input changed before private launch snapshot: {role}')
        paths[role] = str(target)
    return paths
