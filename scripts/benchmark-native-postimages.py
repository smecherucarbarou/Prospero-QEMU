"""Measure complete sparse physical postimage comparison, not guest throughput."""
import json
from pathlib import Path
import sys
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.pmap_batch import difference
from ps5lab.harness import ROOT,write_json


def prior(address,before,after):
    rows=[];start=None
    for n,(a,b) in enumerate(zip(before,after)):
        if a!=b and start is None:start=n
        if start is not None and (a==b or n-start==4096):
            rows.append(dict(address=address+start,bytes_hex=after[start:n].hex()));start=n if a!=b else None
    if start is not None:rows.append(dict(address=address+start,bytes_hex=after[start:].hex()))
    return rows


if __name__=='__main__':
    before=bytes(48<<20);after=bytearray(before)
    for at in (0,4095,4096,25<<20,len(after)-16):after[at:at+8]=b'\xa7'*8
    start=time.perf_counter();old=prior(0,before,after);old_seconds=time.perf_counter()-start
    start=time.perf_counter();new=difference(0,before,after);new_seconds=time.perf_counter()-start
    assert old==new
    result=dict(passed=True,bytes=len(before),old_seconds=old_seconds,new_seconds=new_seconds,
        speedup=old_seconds/new_seconds,scope='Host physical postimage comparison only; every byte remains covered',sony_instruction_credit=0)
    write_json(ROOT/'evidence/native-forward/postimage-performance.json',result)
    print(json.dumps(result),flush=True)
