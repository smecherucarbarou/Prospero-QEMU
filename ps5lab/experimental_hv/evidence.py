"""Compact evidence preservation; original run files are never removed."""
import gzip
from pathlib import Path
import shutil


def pack(run,destination,*,compact_reports=False):
    destination.mkdir(parents=True,exist_ok=False)
    for path in Path(run).iterdir():
        if not path.is_file():continue
        if path.suffix=='.bin' or path.name in ('gdb-transcript.json','qmp.json') or compact_reports and path.name=='report.json':
            (destination/(path.name+'.gz')).write_bytes(gzip.compress(path.read_bytes(),mtime=0))
        else:shutil.copy2(path,destination/path.name)
