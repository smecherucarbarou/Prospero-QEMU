# SPDX-License-Identifier: MIT
"""Central path configuration for host tooling (environment overrides only).

No proprietary kernel or firmware image is distributed with this repository.
"""
import hashlib
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

KERNEL = Path(os.environ['PROSPERO_KERNEL']) if os.environ.get('PROSPERO_KERNEL') else Path('')
UART_ARCHIVE = Path(os.environ.get('PROSPERO_UART_ARCHIVE', ''))


def source_revision():
    """Git HEAD, or a digest of the emulator sources when ROOT is not a repository."""
    if (ROOT / '.git').exists():
        return subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'],
                                       text=True, timeout=5).strip()
    digest = hashlib.sha256()
    for path in sorted((ROOT / 'prospero').rglob('*'), key=lambda p: p.relative_to(ROOT).as_posix()):
        if path.is_file() and '__pycache__' not in path.parts:
            digest.update(path.relative_to(ROOT).as_posix().encode() + b'\0')
            digest.update(hashlib.sha256(path.read_bytes()).digest())
    return 'unversioned-' + digest.hexdigest()
