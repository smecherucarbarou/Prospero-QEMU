"""Targeted saved-state explanation of native pmap placement; no guest mutation."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))

from ps5lab.early_paging import PhysicalCapture
from ps5lab.elf_contract import inspect_elf64,file_offset
from ps5lab.globe_entry_probe import KERNEL,EXPECTED,TABLES
from ps5lab.globe_handoff_probe import decoder
from ps5lab.harness import sha256,write_json
from ps5lab.paging_harness import diagnose


def inspect(directory):
    p=Path(directory);raw=p/'report.json'
    r=json.loads(raw.read_text() if raw.exists() else gzip.decompress(Path(str(raw)+'.gz').read_bytes()))
    t=r['native_cr3_transition'];before=t['before'];after=t['after'];run=Path(r['run_dir'])
    assert sha256(KERNEL)==EXPECTED
    data=KERNEL.read_bytes();c=inspect_elf64(KERNEL);loads=[s for s in c['program_headers'] if s['type']==1]
    batch=next(s for s in reversed(r['steps']) if s['mode']=='native-pmap-batch')
    rw={s['index']:Path(s['after']).read_bytes() for s in batch['rw_snapshots']}
    def read(va,n):
        s=next(s for s in r['handoff']['segment_mapping']['segments'] if s['link_vaddr']<=va and va+n<=s['link_vaddr']+s['memory_bytes'])
        raw=rw[s['index']] if s['index'] in rw else data[s['source_offset']:s['source_offset']+s['file_bytes']]
        off=va-s['link_vaddr'];return raw[off:off+n]
    def q(va,n=8):return int.from_bytes(read(va,n),'little')
    # Exact global operands of the original native physical-address getters.
    fields={hex(va):dict(value=q(va,n),bytes=n) for va,n in
            [(0xffffffff844a6b80,4),(0xffffffff8446d248,8),(0xffffffff819384b0,8),(0xffffffff819384b8,8)]}
    index=q(0xffffffff844a6b80,4)
    window=(((index|0xfffffffffffffe00)<<30)&((1<<64)-1))
    delta=q(0xffffffff8446d248)
    physical_start=(q(0xffffffff819384b0)+delta-window)&((1<<64)-1)
    text_start=(q(0xffffffff819384b8)+delta-window)&((1<<64)-1)
    regions=[(x['pa'],Path(x['path']).read_bytes()) for x in r['pmap_final_regions']]
    loader_walk=diagnose([(TABLES,(run/'tables.bin').read_bytes())],before,40,before['rip'],1,access='execute')
    actual=loader_walk['parts'][0]['walk']['physical_address']
    native_va=(window+actual)&((1<<64)-1)
    alias=diagnose(regions,after,40,native_va,1,access='execute')
    assert alias['allowed'] and alias['parts'][0]['walk']['physical_address']==actual
    intended=diagnose(regions,after,40,after['rip'],6,access='execute')
    assert not intended['allowed'] and intended['parts'][0]['walk']['missing_entry']['index']==5
    windows=[]
    for lo,hi in [(0xffffffff80bccaa0,0xffffffff80bccac8),(0xffffffff80bccae0,0xffffffff80bccb08),
                  (0xffffffff80aa3c64,0xffffffff80aa3cd1),(0xffffffff80aa3f0b,0xffffffff80aa3f4b),
                  (0xffffffff80aa3f88,0xffffffff80aa4009)]:
        off=file_offset(loads,lo,hi-lo);raw=data[off:off+hi-lo]
        windows.append(dict(start=lo,end=hi,sha256=hashlib.sha256(raw).hexdigest(),
            instructions=[dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic,operands=i.op_str)
                          for i in decoder().disasm(raw,lo)]))
    aligned=physical_start&-0x200000
    result=dict(schema='native-cr3-handoff-cause-v1',original_kernel_sha256=EXPECTED,source=str(p),
        cr3_before=before['cr3'],cr3_after=after['cr3'],original_code_physical=actual,
        original_loader_walk=loader_walk,native_missing_walk=intended,native_code_alias_walk=alias,
        getter_inputs=fields,native_window_base=window,physical_delta=delta,
        native_physical_range_start=physical_start,native_text_physical_start=text_start,
        native_first_pd_index=(aligned>>21)&511,linked_rip_pd_index=(before['rip']>>21)&511,
        native_alias_virtual=native_va,original_population_instructions=windows,
        demonstrated_cause='Synthetic loader keeps linked VAs and applies physical_delta to backing; native pmap constructs its kernel window indexed by physical coordinates. It maps the code at window+PA rather than the current linked RIP. The native hierarchy is populated, not merely unfinished.',
        authentic_loader_fix_known=False,authentic_contract='Unknown relocation/placement contract; do not infer a correction to original MPBS inputs.',
        native_alias_page_size=alias['parts'][0]['walk']['page_size'],laboratory_leaf_page_size=4096,
        original_instruction_modified=False,new_sony_execution=False)
    write_json(p/'targeted-handoff-cause.json',result)
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('directory',type=Path);args=parser.parse_args()
    r=inspect(args.directory)
    print(json.dumps({k:hex(r[k]) for k in ('original_code_physical','native_physical_range_start','native_text_physical_start','native_first_pd_index','native_alias_virtual')}))
