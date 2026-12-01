"""Check bounded chunk composition against an existing native batch capture.

No QEMU launch, register injection, artifact modification, or new boot credit.
"""
import argparse
import copy
import json
from pathlib import Path
import re
import sys
import time
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL,EXPECTED
from ps5lab.harness import sha256,write_json
from ps5lab.native_cr3_lab import reconcile_ad
from ps5lab.pmap_lab import PmapMemory
from ps5lab.pmap_batch import model_native_vm_freepages,VM_FREE_END


class CapturedMemory(PmapMemory):
    def check(self,at,size,write=False):
        for region,buffer in self.captured:
            if region['va']<=at and at+size<=region['va']+len(buffer):return
        return super().check(at,size,write)
    def read(self,at,size):
        for region,buffer in self.captured:
            if region['va']<=at and at+size<=region['va']+len(buffer):
                return bytes(buffer[at-region['va']:at-region['va']+size])
        return super().read(at,size)
    def write(self,at,raw,initial=False):
        for region,buffer in self.captured:
            if region['va']<=at and at+len(raw)<=region['va']+len(buffer):
                buffer[at-region['va']:at-region['va']+len(raw)]=raw;return
        return super().write(at,raw,initial=initial)


def restore(stage,record):
    h=json.loads((stage/'handoff.json').read_text());plan=h['plan']
    # All dynamic owner descriptors live after the large steps array. Bound
    # the read, strip diagnostic walks, and match every owner by exact PA/size.
    report=stage/'report.json'
    with report.open('rb') as source:
        source.seek(max(0,report.stat().st_size-(64<<20)))
        tail=source.read(64<<20).decode('utf-8')
    dynamic=[]
    for match in re.finditer(r'"region":\s*\{',tail):
        region,_=json.JSONDecoder().raw_decode(tail,match.end()-1)
        if {'name','va','pa','size','owner'}<=region.keys():
            region={k:v for k,v in region.items() if k not in ('walks','requested_size')}
            if region not in dynamic:dynamic.append(region)
    m=CapturedMemory.__new__(CapturedMemory)
    m.plan=plan;m.data=KERNEL.read_bytes();assert sha256(KERNEL)==EXPECTED
    m.loads=[s for s in inspect_elf64(KERNEL)['program_headers'] if s['type']==1]
    m.pmap_regions=[];m.buffers=[];m.captured=[]
    candidates=plan['pmap_regions']+dynamic
    def read(image,key,digest):
        path=stage/Path(image[key]).name
        if sha256(path)!=image[digest]:raise ValueError('Captured image SHA-256 differs')
        return path.read_bytes()
    for saved in record['pmap_before']:
        region=next(r for r in candidates if (r['pa'],r['size'])==(saved['pa'],saved['size']))
        m.pmap_regions.append(dict(region));m.buffers.append(bytearray(read(saved,'path','sha256')))
    for saved in record['rw_snapshots']:
        s=next(s for s in plan['segment_mapping']['segments'] if s['index']==saved['index'])
        m.captured.append((dict(va=s['link_vaddr'],pa=s['staging_physical'],size=s['memory_bytes']),
                           bytearray(read(saved,'before','before_sha256'))))
    stack=record['stack_snapshot'];m.captured.append((stack['spec'],bytearray(read(stack,'before','before_sha256'))))
    m.active_cr3=True;m.cr3_access_entries={};m.firmware_aliases=[];m.firmware_walk_cache={}
    m.titania_compat=False;m.changed={};m.native_access_state=record['before']
    m.synthetic=[];m.allocations=[];m.pending=[]
    return m


def verify(stage,record,output):
    initial=restore(stage,record);receipts=[]
    for limit in (128,16):
        memory=copy.deepcopy(initial);state=record['before'];events=0;chunks=0;start=time.monotonic()
        while state['rip']!=VM_FREE_END:
            result=model_native_vm_freepages(memory,state,{},max_pages=limit)
            if result is None:raise ValueError(getattr(memory,'vm_free_model_rejection',None))
            memory=result['memory'];state=result['after'];events+=result['events'];chunks+=1
        assert state==record['after'] and events==record['instrumented_instruction_events']
        for saved,(_,buffer) in zip(record['rw_snapshots'],memory.captured):
            assert sha256(stage/Path(saved['after']).name)==saved['after_sha256']
            assert bytes(buffer)==(stage/Path(saved['after']).name).read_bytes()
        stack_after=stage/Path(record['stack_snapshot']['after']).name
        assert sha256(stack_after)==record['stack_snapshot']['after_sha256']
        assert bytes(memory.captured[-1][1])==stack_after.read_bytes()
        for region,buffer,saved in zip(memory.pmap_regions,memory.buffers,record['pmap_after']):
            path=stage/Path(saved['path']).name;assert sha256(path)==saved['sha256']
            reconcile_ad(memory,region,path.read_bytes())
            assert bytes(buffer)==path.read_bytes()
        receipts.append(dict(chunk_limit=limit,chunks=chunks,events=events,seconds=time.monotonic()-start))
    result=dict(passed=True,scope='Existing captured 87-page component, not full Run 16 replay or new native execution',
                new_native_instruction_credit=0,endpoint=record['after']['rip'],receipts=receipts)
    write_json(output,result);print(json.dumps(result),flush=True)
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(__doc__);parser.add_argument('stage',type=Path)
    parser.add_argument('batch',type=Path);parser.add_argument('output',type=Path)
    args=parser.parse_args();verify(args.stage,json.loads(args.batch.read_text()),args.output)
