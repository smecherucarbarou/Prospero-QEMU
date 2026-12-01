"""Bounded extraction from the project's indent=2 historical JSON captures.

This is artifact inspection, not architectural replay verification.
"""
import json
from pathlib import Path
import re
from .artifacts import STREAM_CHUNK

MAX_RECORD=16<<20


def find_offsets(path,needle):
    if not needle:raise ValueError('Empty capture search')
    with Path(path).open('rb') as source:
        offset=0;tail=b''
        while block:=source.read(STREAM_CHUNK):
            raw=tail+block;base=offset-len(tail);at=0
            while (at:=raw.find(needle,at))>=0:
                yield base+at;at+=len(needle)
            offset+=len(block);tail=raw[-(len(needle)-1):] if len(needle)>1 else b''


def pretty_step_at(path,marker,*,with_offset=False):
    """Locate and decode one step enclosing a known byte marker, fail closed."""
    with Path(path).open('rb') as source:
        start=max(0,marker-MAX_RECORD);source.seek(start);prefix=source.read(marker-start)
        boundaries=list(re.finditer(rb'(?:^|\n)    \{\r?\n',prefix))
        if not boundaries:raise ValueError('No bounded indent=2 step before marker')
        # CRLF and LF both identify the literal opening brace.
        begin=start+prefix.rfind(b'{',boundaries[-1].start(),boundaries[-1].end())
        source.seek(begin);raw=source.read(MAX_RECORD+1)
        text=raw.decode('utf-8',errors='strict')
        record,end=json.JSONDecoder().raw_decode(text)
        if len(text[:end].encode('utf-8'))>MAX_RECORD or not begin<=marker<begin+end:
            raise ValueError('Capture record exceeds extraction bound')
        if not isinstance(record,dict) or not {'rip','before','after','mode'}<=record.keys():
            raise ValueError('Marker is not enclosed by an instruction record')
        return (begin,record) if with_offset else record


def find_steps(path,needle):
    seen=set()
    for offset in find_offsets(path,needle):
        begin,record=pretty_step_at(path,offset,with_offset=True)
        if begin not in seen:
            seen.add(begin);yield record
