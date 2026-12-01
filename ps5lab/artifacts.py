"""Transactional, bounded-memory artifact finalization (also usable offline)."""
from contextlib import contextmanager
import gzip
import hashlib
import json
import os
from pathlib import Path
import tempfile

STREAM_CHUNK = 1 << 20
EXPORT_NAMES = ('report.json', 'handoff.json', 'authorization.json', 'launch.json',
    'qmp.json', 'qmp-events.jsonl', 'gdb-transcript.json', 'qemu-trace.log',
    'stderr.log', 'observed-tables.bin', 'synthetic-before.bin', 'synthetic-after.bin',
    'vmmcall-observation.json', 'vmmcall-hle-observation.json', 'sony-hv-integration.json',
    'sony-tmr-contract.json')


def stream_tail(path, offset=0, chunk_size=STREAM_CHUNK):
    if chunk_size <= 0 or offset < 0:
        raise ValueError('Invalid stream bounds')
    with Path(path).open('rb') as source:
        source.seek(offset)
        while block := source.read(chunk_size):
            yield block


def stream_digest(stream, chunk_size=STREAM_CHUNK):
    if chunk_size <= 0:
        raise ValueError('Invalid chunk size')
    digest = hashlib.sha256(); size = 0
    while block := stream.read(chunk_size):
        digest.update(block); size += len(block)
    return size, digest.hexdigest()


def file_digest(path, chunk_size=STREAM_CHUNK):
    with Path(path).open('rb') as source:
        return stream_digest(source, chunk_size)


@contextmanager
def atomic_output(destination, mode='wb', **kwargs):
    """Publish only after the caller has closed and validated its temporary file."""
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix='.' + destination.name + '-', suffix='.partial',
                                dir=destination.parent)
    os.close(fd); partial = Path(name)
    try:
        with partial.open(mode, **kwargs) as output:
            yield output, partial
            output.flush(); os.fsync(output.fileno())
        os.replace(partial, destination)
    finally:
        partial.unlink(missing_ok=True)


def _identity(path):
    stat = Path(path).stat()
    return stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns


def _transfer(source, destination, chunk_size, compressed, compression_level=9):
    source = Path(source); destination = Path(destination)
    if chunk_size <= 0:
        raise ValueError('Invalid chunk size')
    if destination.exists() and os.path.samefile(source, destination):
        if compressed:
            raise ValueError('Cannot compress an artifact onto itself')
        return file_digest(source, chunk_size)
    identity = _identity(source)
    expected = file_digest(source, chunk_size)
    # Repeating an interrupted export does not rewrite a validated artifact.
    if destination.is_file():
        try:
            with (gzip.open(destination, 'rb') if compressed else destination.open('rb')) as old:
                existing = stream_digest(old, chunk_size)
            if existing == expected and _identity(source) == identity:
                return expected
        except (OSError, EOFError):
            pass
    with atomic_output(destination) as (output, partial):
        digest = hashlib.sha256(); size = 0
        with source.open('rb') as input_stream:
            if compressed:
                target = gzip.GzipFile(filename='', fileobj=output, mode='wb', mtime=0, compresslevel=compression_level)
            else:
                target = output
            try:
                while block := input_stream.read(chunk_size):
                    target.write(block); digest.update(block); size += len(block)
            finally:
                if compressed:
                    target.close()
        output.flush(); os.fsync(output.fileno())
        with (gzip.open(partial, 'rb') if compressed else partial.open('rb')) as check:
            actual = stream_digest(check, chunk_size)
        if (size, digest.hexdigest()) != expected or actual != expected or _identity(source) != identity:
            raise ValueError('Artifact source changed or destination failed SHA-256 validation')
    return expected


def copy_stream(source, destination, chunk_size=STREAM_CHUNK):
    return _transfer(source, destination, chunk_size, False)


def gzip_stream(source, destination, chunk_size=STREAM_CHUNK, *, compression_level=9):
    return _transfer(source, destination, chunk_size, True, compression_level)


def export_artifacts(source, destination, *, compact=False, names=EXPORT_NAMES):
    """Recover without QEMU. Commit a receipt after each validated artifact.

    Compact mode exports large JSON as gzip only, leaving the original stage
    untouched. Repeated calls validate and reuse completed files.
    """
    source = Path(source).resolve(); destination = Path(destination).resolve()
    if source == destination:
        raise ValueError('Export destination must differ from the capture stage')
    destination.mkdir(parents=True, exist_ok=True)
    receipt = dict(schema='streaming-artifact-export-v1', source=str(source),
                   complete=False, replay_verification_completed=False, artifacts={})
    for name in names:
        if Path(name).name != name:
            raise ValueError('Artifact name must be a basename')
        path = source / name
        if not path.is_file():
            continue
        compressed = compact and name in ('report.json', 'gdb-transcript.json', 'qmp.json')
        target = destination / (name + '.gz' if compressed else name)
        size, digest = (gzip_stream if compressed else copy_stream)(path, target)
        receipt['artifacts'][name] = dict(path=str(target), source=str(path), bytes=size,
            sha256=digest, encoding='gzip' if compressed else 'identity', verified=True)
        _write_receipt(destination / 'export-receipt.json', receipt)
    receipt['complete'] = True
    _write_receipt(destination / 'export-receipt.json', receipt)
    return receipt


def _write_receipt(path, receipt):
    with atomic_output(path, 'w', encoding='utf-8', newline='\n') as (output, _):
        json.dump(receipt, output, indent=2); output.write('\n')
