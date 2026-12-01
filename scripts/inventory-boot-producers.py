"""Targeted local producer inventory; no decryption, download or execution."""
import hashlib
import argparse
from io import BytesIO
import json
from pathlib import Path
import re
import struct
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json
from ps5lab.firmware import parse_slb2,FirmwareFormatError
from ps5lab.firmware_components import parse_elf

OUT=ROOT/'evidence/globe700-boot-contract'
ORIGINAL=ROOT/'research/Prototype Globe PS5 Devkit Files/extracted'


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reuse-search',action='store_true',help='Reuse this iteration\'s literal search after the source inventory identity checks')
    args=parser.parse_args()
    invpath=ROOT/'evidence/prototype-700/accompanying-inventory.json'
    inv=json.loads(invpath.read_text());native={x['path']:x for x in inv['native']}
    records=[];changed=[]
    for row in inv['files']:
        path=Path(row['path']);st=path.stat()
        unchanged=(st.st_size,st.st_mtime_ns)==(row['bytes'],row['mtime_ns'])
        digest=row['sha256'] if unchanged else sha256(path)
        if digest!=row['sha256']:changed.append(str(path))
        info=native.get(str(path),{});fmt=info.get('format','data/other')
        records.append(dict(path=str(path.relative_to(ROOT)),bytes=st.st_size,mtime_ns=st.st_mtime_ns,
            sha256=digest,hash_status='existing SHA reused after size+mtime identity check' if unchanged else 'recomputed',
            format=fmt,architecture=info.get('architecture'),identifier=info.get('type'),
            provenance='User-supplied prototype extraction; matching index.dat attributes release 07.00_t_release_manu; acquisition and signature unauthenticated',
            original_cold_boot_producer_verified=False,
            usable_plaintext_code=fmt=='ELF64',
            protected_or_packed='SELF entry flags; no decryption' if fmt=='Sony SELF' else 'No ELF-layer packing established' if fmt=='ELF64' else 'unknown/not applicable',
            role='kernel candidate' if row['relative_path']=='700_t_manu_kernel.elf' else
                'system userspace/library according to path and Sony ELF type; not promoted to a pre-entry loader' if fmt in ('ELF64','Sony SELF') else 'data candidate'))
    assert not changed,changed
    # Existing inventory references cover captures/EFI/serial/older firmware;
    # they are evidence records, not independent authentication of firmware.
    supporting=[]
    for name in ['evidence/globe700-handoff/recovered-preload.json',
                 'evidence/globe700-boot-prerequisites/kdata-page-correspondence.json.gz',
                 'evidence/globe700-boot-prerequisites/manifest.json',
                 'evidence/globe700-rea/manifest.json',
                 'evidence/globe700-sony-msr/independent-execution.json',
                 'evidence/globe700-sony-msr/execution/serial.log',
                 'evidence/globe700-sony-msr/execution/debugcon.log']:
        path=ROOT/name
        if path.is_file():supporting.append(dict(path=name,bytes=path.stat().st_size,sha256=sha256(path),
            format='gzip JSON evidence' if name.endswith('.gz') else 'JSON evidence' if name.endswith('.json') else 'Our experiment serial log',
            provenance='Existing local derived analysis or experimental capture; not an original cold-boot producer'))
    # Inspect boot/security-labelled existing 10.60 components from the earlier
    # bounded extraction manifest, not by treating names as proof of code.
    firmware=json.loads((ROOT/'evidence/phase15/firmware-components.json').read_text())
    component_records=[]
    wanted={3,4,5,10,11,14,21,256,257,258,259,260,261,262,513}
    for row in firmware['components']:
        if row.get('segment_id') not in wanted or not row['path'].startswith('components/'):continue
        path=ROOT/'research/firmware-1060'/row['path'];assert path.stat().st_size==row['bytes']
        a=row['analysis']
        component_records.append(dict(path=str(path.relative_to(ROOT)),bytes=row['bytes'],sha256=row['sha256'],
            hash_status='Prior component extraction manifest; size checked, no redundant full rehash',
            format=a['format'],encryption=a['encryption'],compression=a['compression'],
            plaintext_executable=a['plaintext_executable'],architecture=a['architecture'],
            source_manifest='evidence/phase15/firmware-components.json',source_segment_id=row['segment_id'],
            provenance='Existing readable 10.60-labelled extraction; different version from Globe 7.00; component label alone does not authenticate producer',
            relevance='upstream/security/peripheral candidate; no demonstrated path to Globe entry'))
    for name in ('259_oberon_sec_ldr_c.bin','260_oberon_sec_ldr_d.bin','14_eap_kbl.bin','5_kernel.bin','11_titania.bls'):
        path=ROOT/'research/repaired-firmware-403-AIO/PUP_Extracted'/name
        if not path.is_file():continue
        with path.open('rb') as stream:prefix=stream.read(64)
        component_records.append(dict(path=str(path.relative_to(ROOT)),bytes=path.stat().st_size,sha256=sha256(path),
            hash_status='Targeted candidate freshly hashed',prefix_hex=prefix.hex(),
            format='SLB2 container' if prefix.startswith(b'SLB2') else 'Opaque component; no demonstrated plaintext x86 loader',
            compression='unknown',encryption='unknown; no decryption attempted',plaintext_executable=False,
            provenance='Existing 4.03-labelled repaired extraction; reconstruction provenance and version differ from Globe 7.00',
            relevance='Boot/security/peripheral filename candidate only; no reachable Globe handoff established'))
    # Search each plaintext ELF once, including direct handoff and UTF-16
    # patterns not covered by the earlier consumer-only ASCII search.
    patterns={'MPBS':b'MPBS','MPBS_utf16le':'MPBS'.encode('utf-16le'),
        'MPBS_utf16be':'MPBS'.encode('utf-16be'),'globe_entry_qword':struct.pack('<Q',0xffffffff80450280),
        'low_block_imm32':struct.pack('<I',0x9b000),'bootstrap_scalar_imm32':struct.pack('<I',0x9bf4c)}
    hits=[];files=0;total=0;counts={k:0 for k in patterns}
    prior_search=OUT/'producer-search.json'
    if args.reuse_search:
        cached=json.loads(prior_search.read_text())
        assert cached['patterns']=={k:v.hex() for k,v in patterns.items()},'Cached search patterns changed'
        plaintext=[r for r in inv['native'] if r['format']=='ELF64']
        assert cached['plaintext_elf_files']==len(plaintext)
        assert cached['bytes_scanned']==sum(Path(r['path']).stat().st_size for r in plaintext)
        hits=cached['hits'];files=cached['plaintext_elf_files'];total=cached['bytes_scanned'];counts=cached['counts']
    for row in ([] if args.reuse_search else inv['native']):
        if row['format']!='ELF64':continue
        path=Path(row['path']);data=path.read_bytes();files+=1;total+=len(data)
        assert hashlib.sha256(data).hexdigest()==row['sha256']
        try:elf=parse_elf(BytesIO(data),len(data))
        except FirmwareFormatError:elf=None
        for label,pattern in patterns.items():
            at=0
            while True:
                at=data.find(pattern,at)
                if at<0:break
                counts[label]+=1
                load=[s for s in elf['program_headers'] if s['type']==1 and s['offset']<=at and at+len(pattern)<=s['offset']+s['filesz']] if elf else []
                hits.append(dict(path=str(path.relative_to(ROOT)),pattern=label,file_offset=at,
                    mapped_va=(load[0]['vaddr']+at-load[0]['offset']) if len(load)==1 else None,
                    in_executable_load=bool(len(load)==1 and load[0]['flags']&1),
                    surrounding_hex=data[max(0,at-12):at+len(pattern)+12].hex(),
                    classification='Candidate only; instruction reachability and producer role unproven'))
                at+=1
    for hit in hits:
        label=hit['pattern'];path=hit['path'];context=hit['surrounding_hex']
        if label=='MPBS':role='consumer comparison immediate, not a structure or provisioning writer'
        elif label=='globe_entry_qword':role='ELF header entry field, not an external handoff reference'
        elif label=='bootstrap_scalar_imm32':
            role='original absolute bootstrap read/clear consumer' if path.endswith('700_t_manu_kernel.elf') else 'incidental relative CALL/MOV displacement; not a physical reference'
        elif hit['in_executable_load']:
            role='known consumer base literal' if hit['mapped_va'] in (0xffffffff808c481c,0xffffffff808c4ac3) else 'incidental relative displacement or register-based offset/generic immediate; no provisioning or handoff evidence'
        else:role='non-executable literal occurrence; ownership and handoff reachability unproven'
        hit['role_assessment']=role;hit['producer_verified']=False
    # NAND1 has an embedded declared SLB2 extent plus opaque trailing bytes.
    # Validate the declared extent, never silently call the entire image SLB2.
    nand=[]
    for name in ('nandgroup0.bin','nandgroup1.bin'):
        path=ORIGINAL/name;data=path.read_bytes();found={}
        for label,pattern in {'ELF':b'\x7fELF','SELF':b'\x4f\x15\x3d\x1d','PUP_or_SELF':b'\x54\x14\xf5\xee',
            'MPBS':b'MPBS','MPBS_utf16le':'MPBS'.encode('utf-16le'),'SLB2':b'SLB2','GPT':b'EFI PART'}.items():
            offsets=[];at=0
            while True:
                at=data.find(pattern,at)
                if at<0:break
                offsets.append(at);at+=1
            found[label]=offsets
        item=dict(path=str(path.relative_to(ROOT)),bytes=len(data),sha256=hashlib.sha256(data).hexdigest(),
            prefix_hex=data[:64].hex(),matches=found,original_boot_contract_verified=False)
        if data.startswith(b'SLB2'):
            declared=struct.unpack_from('<I',data,16)[0]*512
            if not 32<=declared<=len(data):raise ValueError('NAND SLB2 extent out of bounds')
            table=parse_slb2(BytesIO(data[:declared]),declared)
            item.update(format='Declared SLB2 prefix with separately retained trailing bytes',declared_container_bytes=declared,
                declared_container_sha256=hashlib.sha256(data[:declared]).hexdigest(),slb2=table,
                trailing_bytes=len(data)-declared,
                radio_firmware_strings_present=all(p in data[:declared] for p in (b'DEVAPC',b'WF_ACTIVATE_CAL',b'AXI Bus monitor')),
                role='Peripheral/radio candidate supported by payload strings and related wlanbt directory, not a verified x86 kernel loader')
            related=ROOT/'research/firmware-1060/components/seg-029-id-201-wlanbt.bin'
            rd=related.read_bytes();rc=parse_slb2(BytesIO(rd),len(rd))
            equivalent=next(e for e in rc['entries'] if e['name']=='C0030003')
            blob=rd[equivalent['offset']:equivalent['offset']+equivalent['size']]
            nested=parse_slb2(BytesIO(blob),len(blob))
            item['related_1060_component']=dict(path=str(related.relative_to(ROOT)),member='C0030003',
                same_nested_member_names=[e['name'] for e in nested['entries']]==[e['name'] for e in table['entries']],
                exact_bytes_equal=blob==data[:declared],sha256=hashlib.sha256(blob).hexdigest(),
                implication='Matching directory family, different payload identity; no automatic firmware version attribution')
        else:item.update(format='SIE-labelled opaque NAND group; no parsed executable/header-to-code contract',
            encryption='Unknown; high entropy or a company string is not encryption proof',compression='unknown',
            role='Potential upstream storage candidate, no exposed loader code or MPBS record recovered')
        nand.append(item)
    write_json(OUT/'artifact-inventory.json',dict(schema='targeted-original-boot-artifact-inventory-v1',
        inventory_reference=dict(path=str(invpath.relative_to(ROOT)),sha256=sha256(invpath)),
        original_extraction_files=records,upstream_component_candidates=component_records,nand_groups=nand,supporting_evidence=supporting,
        provenance_authenticated=False,no_new_material_downloaded=True,no_payload_decrypted=True))
    write_json(OUT/'producer-search.json',dict(plaintext_elf_files=files,bytes_scanned=total,
        patterns={k:v.hex() for k,v in patterns.items()},counts=counts,hits=hits,
        original_mpbs_producer_found=False,
        limitations=['Absence of literal patterns does not exclude indirect copies, dynamically built markers, packed or protected producers',
            'System eboot files are not promoted to cold-boot components by filename',
            'No original pre-entry x86 loader path established from these artifacts']))
    print(json.dumps(dict(inventory_files=len(records),plaintext_elf_files=files,search_bytes=total,
        pattern_counts=counts,boot_component_candidates=len(component_records),
        nand1_declared_extent=nand[1].get('declared_container_bytes'),producer_found=False)))


if __name__=='__main__':main()
