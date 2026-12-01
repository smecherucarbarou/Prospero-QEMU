"""Bind kernel format observations to existing Phase 15 artifacts and PUP bytes."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.binary_profile import profile_binary
from ps5lab.firmware import range_sha256
from ps5lab.firmware_components import file_hash
from ps5lab.harness import ROOT,write_json


def main():
    out=ROOT/'evidence/phase16';out.mkdir(parents=True,exist_ok=True)
    inventory_path=ROOT/'evidence/phase15/firmware-components.json'
    previous=json.loads((ROOT/'evidence/phase15/manifest.json').read_text(encoding='utf-8'))
    if file_hash(inventory_path)!=previous['files']['firmware-components.json']:raise ValueError('Inventory identity differs')
    inventory=json.loads(inventory_path.read_text(encoding='utf-8'))
    source=ROOT/'firmware/1060/PS5UPDATE1.PUP.dec'
    expected='6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87'
    if file_hash(source)!=expected:raise ValueError('Primary PUP changed')
    segment=inventory['pup']['segments'][16]
    record=next(r for r in inventory['components'] if r.get('segment_index')==16)
    kernel=ROOT/'research/firmware-1060'/record['path']
    if file_hash(kernel)!=record['sha256']:raise ValueError('Kernel component changed')
    with source.open('rb') as f:source_range_sha256=range_sha256(f,segment['offset'],segment['stored_bytes'])
    if source_range_sha256!=record['sha256']:raise ValueError('Component differs from its original PUP interval')
    report=profile_binary(kernel)
    table_record=next(r for r in inventory['components'] if r.get('segment_index')==segment['table_index'])
    table_path=ROOT/'research/firmware-1060'/table_record['path']
    if file_hash(table_path)!=table_record['sha256']:raise ValueError('PUP block table changed')
    table=table_path.read_bytes();blocks=[]
    with kernel.open('rb') as stream:
        at=0
        while payload:=stream.read(segment['block_bytes']):
            digest=hashlib.sha256(payload).hexdigest();i=len(blocks)
            blocks.append(dict(index=i,offset=at,bytes=len(payload),sha256=digest,
                literal_sha256_matches_opaque_table_slot=bytes.fromhex(digest)==table[i*32:(i+1)*32]))
            at+=len(payload)
    report['pup_binding']=dict(source_sha256=expected,source_offset=segment['offset'],source_bytes=segment['stored_bytes'],
        source_range_sha256=source_range_sha256,segment_id=segment['id'],compressed=segment['compressed'],
        blocked=segment['blocked'],block_bytes=segment['block_bytes'],block_count=segment['block_count'],
        table_path=table_record['path'],table_sha256=table_record['sha256'],blocks=blocks,
        literal_block_digest_matches=sum(b['literal_sha256_matches_opaque_table_slot'] for b in blocks),
        table_interpretation='Literal SHA-256 over exported blocks is only a tested hypothesis; algorithm and covered bytes are not authenticated. Mismatches do not establish corruption, encryption or failed extraction.',
        native_internal_container_boundaries_established=False)
    if file_hash(source)!=expected:raise ValueError('Original changed during profiling')
    write_json(out/'kernel-profile.json',report)
    print(json.dumps(dict(bytes=report['bytes'],sha256=report['sha256'],
        entropy=report['global_entropy_bits_per_byte'],kernel_format='unknown',
        literal_table_matches=report['pup_binding']['literal_block_digest_matches'],
        pup_range_byte_identical=True,boot_justified=False),indent=2))


if __name__=='__main__':main()
