"""Compact newly validated batch images without retaining duplicate raw files."""
import gzip
import hashlib
from pathlib import Path
from .artifacts import gzip_stream,stream_digest
from .harness import sha256


def snapshot_sha256(path):
    path=Path(path)
    if path.suffix!='.gz':return sha256(path)
    with gzip.open(path,'rb') as source:return stream_digest(source)[1]


def snapshot_bytes(path):
    path=Path(path)
    if path.suffix!='.gz':return path.read_bytes()
    with gzip.open(path,'rb') as source:raw=source.read((64<<20)+1)
    if len(raw)>64<<20:raise ValueError('Native physical snapshot exceeds its bounded owner size')
    return raw


def compact_batch(item,run,cache):
    run=Path(run).resolve();objects=run/'snapshot-objects';objects.mkdir(exist_ok=True)
    def store(path,digest):
        source=Path(path).resolve()
        if source.parent!=run or not source.name.startswith('pmap-batch-'):
            raise ValueError('Refusing to compact an original or foreign capture')
        if sha256(source)!=digest:raise ValueError('Native image changed before compaction')
        previous=cache.get(digest)
        if previous and Path(previous['path']).is_file() and sha256(previous['path'])==previous['storage_sha256']:
            target=Path(previous['path'])
        else:
            target=objects/(digest+'.bin.gz')
            _,actual=gzip_stream(source,target,compression_level=1)
            if actual!=digest:raise ValueError('Compressed native snapshot digest differs')
            cache[digest]=dict(path=str(target),storage_sha256=sha256(target))
        # Only the just-generated duplicate is removed, after a verified archive
        # exists. Prior segments and all original Run 16 evidence are immutable.
        source.unlink()
        return str(target)
    for image in item['rw_snapshots']:
        for key in ('before','after'):image[key]=store(image[key],image[key+'_sha256'])
    for key in ('pmap_before','pmap_after'):
        for image in item[key]:image['path']=store(image['path'],image['sha256'])
    if item.get('stack_snapshot'):
        image=item['stack_snapshot']
        for key in ('before','after'):image[key]=store(image[key],image[key+'_sha256'])
    item['snapshot_encoding']='verified-gzip-content-addressed-v1'
