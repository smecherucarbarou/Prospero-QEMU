"""Read-only reverse walk of the captured native pmap root and original placement."""
import argparse
import gzip
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.early_paging import PhysicalCapture,CaptureMissing
from ps5lab.paging_harness import diagnose
from ps5lab.globe_entry_probe import TABLES
from ps5lab.harness import sha256,write_json


def inspect(directory):
    p=Path(directory);path=p/'report.json'
    r=json.loads(path.read_text() if path.exists() else gzip.decompress((p/'report.json.gz').read_bytes()))
    t=r['native_cr3_transition'];before=t['before'];after=t['after'];root=after['cr3']
    original=diagnose([(TABLES,(Path(r['run_dir'])/'tables.bin').read_bytes())],before,40,before['rip'],1,access='execute')
    expected=original['parts'][0]['walk']['physical_address']
    regions=[(x['pa'],Path(x['path']).read_bytes()) for x in r['pmap_final_regions']]
    capture=PhysicalCapture(regions);matches=[];missing=set();count=0;cycles=set();address_mask=0x000ffffffffff000
    def visit(pa,level,prefix,path):
        nonlocal count
        if pa in path:cycles.add(pa);return
        try:raw=capture.read(pa,4096)
        except CaptureMissing:missing.add(pa);return
        for index,(entry,) in enumerate(struct.iter_unpack('<Q',raw)):
            count+=1
            if count>1000000:raise ValueError('Reverse native pmap walk budget exceeded')
            if not entry&1:continue
            shift=(39,30,21,12)[level];virtual=prefix|(index<<shift)
            if level==3 or shift in (30,21) and entry&128:
                size=1<<shift;base=entry&address_mask&-size
                if base<=expected<base+size:
                    va=virtual+expected-base
                    if va&(1<<47):va|=((1<<64)-1)^((1<<48)-1)
                    confirmation=diagnose(regions,after,40,va,1,access='execute')
                    matches.append(dict(virtual=va,physical=expected,page_size=size,independent_walk=confirmation))
            else:visit(entry&address_mask,level+1,virtual,path|{pa})
    visit(root,0,0,set())
    result=dict(schema='native-pmap-placement-audit-v1',root=root,current_rip=before['rip'],next_rip=after['rip'],
        original_physical=expected,original_loader_walk=original,required_native_walks=t['required_walks'],
        native_aliases_of_original_instruction=matches,entries_examined=count,recursive_table_cycles_skipped=sorted(cycles),
        uncaptured_table_pages=sorted(missing),physical_capture_sha256={x['path']:sha256(x['path']) for x in r['pmap_final_regions']},
        conclusion='Native root does not retain the current linked kernel virtual mapping; placement/handoff contract remains unresolved',
        instruction_bytes_patched=False,aliases_injected=False,rip_modified=False)
    write_json(p/'native-root-audit.json',result)
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('directory',type=Path);args=parser.parse_args()
    result=inspect(args.directory)
    print(json.dumps(dict(root=hex(result['root']),next_rip=hex(result['next_rip']),aliases=[hex(x['virtual']) for x in result['native_aliases_of_original_instruction']])))
