"""Rank a small existing upstream set; inspect one newly located NAND envelope."""
import gzip
import hashlib
import json
from pathlib import Path
import struct
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.boot_envelope import MAGIC,parse_envelope

OUT=ROOT/'evidence/globe700-entry-research'


def main():
    inventory=json.loads(gzip.decompress((ROOT/'evidence/globe700-boot-contract/artifact-inventory.json.gz').read_bytes()))
    components=inventory['upstream_component_candidates'];ranked=[];containers=[]
    # No broad re-inventory or scan of the 654 userspace ELFs.
    wanted=[('seg-023-id-103',1),('seg-024-id-104',1),('seg-018-id-00e',3),('seg-016-id-005',4)]
    for needle,rank in wanted:
        row=next(r for r in components if needle in r['path']);p=ROOT/row['path'];raw=p.read_bytes()
        assert len(raw)==row['bytes'] and hashlib.sha256(raw).hexdigest()==row['sha256']
        info=dict(rank=rank,path=str(p.relative_to(ROOT)),bytes=len(raw),sha256=row['sha256'],
            provenance=row['provenance'],architecture=None,usable_handoff_code=False,
            original_boot_stage_confirmed=False,mpbs_producer_found=False)
        if raw.startswith(MAGIC):
            envelope=parse_envelope(raw,exact=True);containers.append(dict(**info,envelope=envelope))
            info.update(format='Secure-loader-labelled envelope family',header=envelope,
                conclusion='Structural extents validated; payload remains opaque. Architecture and pre-entry control flow unavailable.',
                stop='No interpretable executable image; no random-byte disassembly or decryption')
        elif needle.startswith('seg-018'):
            words=struct.unpack_from('<4I',raw)
            assert words[2]+words[3]==len(raw)
            info.update(format='EAP wrapper candidate',header_words=list(words),
                extent_relation='word[2]+word[3] equals file size; meaning/ordering of regions not authenticated',
                conclusion='No established x86 executable or Globe handoff; component name is not stage evidence',
                stop='Opaque payload')
        else:info.update(format='Opaque kernel-labelled payload',conclusion='No plaintext loader/entry ABI available',stop='Opaque payload')
        ranked.append(info)
    nand=inventory['nand_groups'][0];p=ROOT/nand['path'];raw=p.read_bytes()
    assert hashlib.sha256(raw).hexdigest()==nand['sha256']
    at=0;members=[]
    while True:
        at=raw.find(MAGIC,at)
        if at<0:break
        envelope=parse_envelope(raw,at);blob=raw[at:envelope['end']]
        members.append(dict(**envelope,sha256=hashlib.sha256(blob).hexdigest(),
            header_sha256=hashlib.sha256(blob[:envelope['header_bytes']]).hexdigest(),
            payload_sha256=hashlib.sha256(blob[envelope['header_bytes']:]).hexdigest(),
            same_bytes_as_inspected_1060=[r['path'] for r in containers if r['sha256']==hashlib.sha256(blob).hexdigest()],
            plaintext_architecture_identified=False,producer_or_handoff_recovered=False))
        at+=1
    assert len(members)==1 and members[0]['offset']==0x800
    ranked.append(dict(rank=2,path=nand['path'],bytes=len(raw),sha256=nand['sha256'],
        provenance='User-supplied Globe-labelled NAND; acquisition/signature unauthenticated',
        format='SIE-labelled NAND containing one structurally validated secure-loader-family envelope',
        new_evidence='Bounded embedded envelope at file 0x800, extent ending 0x64560',
        header_prefix_words=list(struct.unpack_from('<8I',raw,0x800)),members=members,
        architecture=None,usable_handoff_code=False,original_boot_stage_confirmed=False,
        conclusion='A same-family container is present in the Globe NAND, but differs from inspected 10.60 payloads; no version/architecture/boot-stage identity inferred',
        stop='Opaque member; MPBS producer and initial paging unavailable'))
    ranked.append(dict(rank=5,path=inventory['nand_groups'][1]['path'],
        sha256=inventory['nand_groups'][1]['sha256'],bytes=inventory['nand_groups'][1]['bytes'],
        format=inventory['nand_groups'][1]['format'],
        investigation='Prior validated SLB2 prefix and radio strings reused; not rescanned',
        conclusion='Peripheral/radio candidate, lower priority for x86 pre-entry handoff',
        stop='No new evidence linking it to kernel entry'))
    write_json(OUT/'boot-candidates.json',dict(schema='ranked-existing-preentry-candidates-v1',
        candidates=sorted(ranked,key=lambda r:(r['rank'],r['path'])),new_nand_envelopes=members,
        original_handoff_identified=False,original_mpbs_producer_found=False,
        broad_inventory_repeated=False,encrypted_payloads_decrypted=False,
        external_material_downloaded=False,sony_instructions_executed=0))
    print(json.dumps(dict(candidates=len(ranked),nand_member_offset=hex(members[0]['offset']),
        nand_member_end=hex(members[0]['end']),handoff_found=False)))


if __name__=='__main__':main()
