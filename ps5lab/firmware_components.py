"""Bounded extraction of structurally accessible PUP data. No crypto or execution.

Names are public-tool ID labels, not proof of a component's contents. SELF
program headers describe an embedded executable, never a recovered plaintext ELF.
"""
from collections import Counter
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import stat
import struct
import zipfile
import zlib
import xml.etree.ElementTree as ET

from .firmware import FirmwareFormatError, parse_slb2, range_sha256, read_at
from .exfat_reader import ExfatReader

CHUNK=1<<20
MAX_COMPONENT=4<<30
PUP_MAGIC=0xeef51454
LABELS={1:'eula.xml',2:'updatemode.self',3:'emc_salina_a.bin',4:'mbr.bin',5:'kernel.bin',
    0xa:'CP.bin',0xb:'titania.bls',0xc:'version_name.xml',0xd:'emc_salina_b.bin',
    0xe:'eap_kbl.bin',0xf:'bd_firm_info.json',0x10:'emc_salina_c.bls',0x11:'floyd_salina_c.bls',
    0x12:'usb_pdc_salina_c.bls',0x14:'emc_salina_d.bls',0x15:'eap_kbl_2.bin',0x16:'font.zip',
    0x100:'ariel_sec_ldr_a.bin',0x101:'oberon_sec_ldr_a.bin',0x102:'oberon_sec_ldr_b.bin',
    0x103:'oberon_sec_ldr_c.bin',0x104:'oberon_sec_ldr_d.bin',0x105:'oberon_sec_ldr_e.bin',
    0x106:'oberon_sec_ldr_f.bin',0x201:'wlanbt.bin',0x203:'ssd0.system_b',0x204:'ssd0.system_ex_b'}


def file_hash(path):
    with Path(path).open('rb') as stream:return range_sha256(stream,0,Path(path).stat().st_size)


def safe_relative(name):
    if not name or any(c in name for c in '\\:\x00<>"|?*'):
        raise FirmwareFormatError('Unsafe extraction path')
    parts=name.split('/')
    if any(p in ('','.', '..') or p.endswith((' ','.')) for p in parts):
        raise FirmwareFormatError('Unsafe extraction path')
    if any(re.fullmatch(r'(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\..*)?',p,re.I) for p in parts):
        raise FirmwareFormatError('Reserved Windows extraction name')
    if PurePosixPath(name).is_absolute():raise FirmwareFormatError('Absolute extraction path')
    return name


def parse_accessible_pup(stream,size):
    h=read_at(stream,size,0,32)
    magic,format_word,kind,flags,unknown_b,header_bytes,hash_bytes,declared,count,hash_count,reserved=struct.unpack('<IIHBBHHQHHI',h)
    if magic!=PUP_MAGIC:raise FirmwareFormatError('Not a PUP')
    if declared!=size or not 1<=count<=1024:
        raise FirmwareFormatError('No structurally accessible extended PUP header (size/count mismatch); do not decrypt')
    if header_bytes<32+count*32 or header_bytes+hash_bytes>size:
        raise FirmwareFormatError('PUP table exceeds declared header')
    table=read_at(stream,size,32,count*32);segments=[]
    for i in range(count):
        bits,bits2,offset,stored,plain=struct.unpack_from('<IIQQQ',table,i*32)
        if not stored or not plain or offset<header_bytes+hash_bytes or offset+stored>size or plain>MAX_COMPONENT:
            raise FirmwareFormatError('PUP segment bounds/expansion limit')
        segments.append(dict(index=i,id=bits>>20,flags=bits,flags2=bits2,offset=offset,
            stored_bytes=stored,decoded_bytes=plain,compressed=bool(bits&8),blocked=bool(bits&0x800),
            table=bool(bits&1),special=bits>>28 in (14,15)))
    overlaps=[]
    ordered=sorted(segments,key=lambda s:s['offset'])
    for a,b in zip(ordered,ordered[1:]):
        overlap=a['offset']+a['stored_bytes']-b['offset']
        if overlap>0:
            # Existing decrypted dumps retain encoded compression padding lengths.
            # Only a bounded trailing overlap is tolerated and explicitly recorded.
            if not a['compressed'] or overlap>15 or a['offset']>=b['offset']:
                raise FirmwareFormatError('Unexplained overlapping PUP segments')
            overlaps.append(dict(a=a['index'],b=b['index'],bytes=overlap,
                interpretation='Declared compressed tail overlaps next segment; original spans retained, no padding bytes treated as decoded data'))
    for segment in segments:
        if segment['blocked']:
            tables=[t for t in segments if t['table'] and t['id']==segment['index'] and not t['special']]
            if len(tables)!=1:raise FirmwareFormatError('Missing/ambiguous block table')
            segment['table_index']=tables[0]['index']
            segment['block_bytes']=1<<(((segment['flags']>>12)&15)+12)
            segment['block_count']=(segment['decoded_bytes']+segment['block_bytes']-1)//segment['block_bytes']
            if segment['block_count']>1<<20:raise FirmwareFormatError('Excessive block count')
    return dict(magic='0xeef51454',format_word=format_word,kind=kind,flags=flags,unknown_b=unknown_b,
        header_bytes=header_bytes,hash_bytes=hash_bytes,declared_file_bytes=declared,
        segment_count=count,hash_count_raw=hash_count,reserved=reserved,segments=segments,
        declared_overlaps=overlaps,extended_header_accessible=True,signature_authenticated=False)


def copy_chunks(stream,size,offset,length):
    if offset<0 or length<0 or offset+length>size:raise FirmwareFormatError('Copy outside input')
    stream.seek(offset)
    while length:
        data=stream.read(min(length,CHUNK))
        if not data:raise FirmwareFormatError('Truncated copy')
        yield data;length-=len(data)


def inflate_chunks(stream,size,offset,length,expected,stats):
    """Validate zlib checksum, EOF and exact output length with bounded buffers."""
    if expected<0 or expected>MAX_COMPONENT:raise FirmwareFormatError('Expansion limit')
    decoder=zlib.decompressobj();produced=0;consumed=0
    try:
        for chunk in copy_chunks(stream,size,offset,length):
            pending=chunk
            while pending and not decoder.eof:
                before=len(pending)
                result=decoder.decompress(pending,min(CHUNK,expected-produced+1))
                pending=decoder.unconsumed_tail
                consumed+=before-len(pending)-len(decoder.unused_data)
                produced+=len(result)
                if produced>expected:raise FirmwareFormatError('Decompression exceeds declared size')
                if result:yield result
                if not result and len(pending)==before and not decoder.eof:raise FirmwareFormatError('Inflater made no progress')
            if decoder.eof:break
    except zlib.error as exc:raise FirmwareFormatError('Invalid zlib stream/checksum') from exc
    if not decoder.eof or produced!=expected:raise FirmwareFormatError('Truncated zlib stream or wrong decoded length')
    stats.update(zlib_eof=True,zlib_checksum_valid=True,consumed_bytes=consumed,
        available_bytes=length,trailing_bytes=length-consumed,decoded_bytes=produced)


def block_plan(stream,size,segment,table):
    count=segment['block_count'];unit=segment['block_bytes']
    if table['compressed'] or table['blocked']:raise FirmwareFormatError('Unsupported compressed/nested block table')
    stride=40 if segment['compressed'] else 32
    if table['stored_bytes']!=count*stride:raise FirmwareFormatError('Block table length mismatch')
    if not segment['compressed']:
        if segment['stored_bytes']!=segment['decoded_bytes']:raise FirmwareFormatError('Uncompressed blocked length mismatch')
        return [dict(index=i,relative=i*unit,stored_bytes=min(unit,segment['decoded_bytes']-i*unit),
            expected_bytes=min(unit,segment['decoded_bytes']-i*unit),compressed=False) for i in range(count)]
    extents=read_at(stream,size,table['offset']+32*count,8*count)
    mask=0x1ff if segment['flags2']&1 else 0xf
    cursor=0;blocks=[]
    for i in range(count):
        relative,encoded=struct.unpack_from('<II',extents,i*8)
        expected=min(unit,segment['decoded_bytes']-i*unit)
        unpadded=(encoded&~mask)-(encoded&mask)
        raw=unpadded==unit or (i==count-1 and encoded==expected)
        span=expected if raw else encoded&~mask
        payload=span if raw else span-(encoded&mask)
        start=relative if relative else cursor
        if payload<=0 or start<cursor or start+span>segment['stored_bytes']:
            raise FirmwareFormatError('Invalid/nonmonotonic block extent')
        blocks.append(dict(index=i,relative=start,stored_bytes=span,payload_bytes=payload,
            expected_bytes=expected,compressed=not raw,padding_bytes=span-payload,encoded_size=encoded))
        cursor=start+span
    return blocks


class SafeOutput:
    def __init__(self,root,max_bytes=8<<30):
        self.root=Path(root).resolve();self.root.mkdir(parents=True,exist_ok=True)
        self.max_bytes=max_bytes;self.total=0;self.seen=set()

    def write(self,name,chunks,expected):
        safe_relative(name);path=self.root/Path(name)
        if name.casefold() in self.seen:raise FirmwareFormatError('Duplicate/case-colliding output path')
        self.seen.add(name.casefold())
        if not path.resolve().is_relative_to(self.root):raise FirmwareFormatError('Output escapes isolated root')
        if expected<0 or self.total+expected>self.max_bytes:raise FirmwareFormatError('Extraction byte budget exceeded')
        path.parent.mkdir(parents=True,exist_ok=True)
        partial=path.with_name(path.name+'.partial');existing=path.exists()
        digest=hashlib.sha256();written=0
        # Cached outputs are accepted only after recomputing expected bytes from
        # the current source, not by trusting a previous inventory.
        sink=None if existing else partial.open('xb')
        try:
            for chunk in chunks:
                written+=len(chunk)
                if written>expected:raise FirmwareFormatError('Output exceeds expected size')
                digest.update(chunk)
                if sink:sink.write(chunk)
            if written!=expected:raise FirmwareFormatError('Short extraction')
        finally:
            if sink:sink.close()
        sha=digest.hexdigest()
        if existing:
            if path.stat().st_size!=expected or file_hash(path)!=sha:
                raise FirmwareFormatError('Existing output differs; never overwrite')
        else:
            os.link(partial,path);partial.unlink()
        self.total+=written
        return dict(path=name,bytes=written,sha256=sha)


def parse_elf(stream,size,offset=0,metadata_limit=None):
    ident=read_at(stream,size,offset,16)
    if ident[:4]!=b'\x7fELF' or ident[4] not in (1,2) or ident[5:7]!=b'\x01\x01':
        raise FirmwareFormatError('Not ELF32/64 little-endian version 1')
    bits=64 if ident[4]==2 else 32;header_size,program_size=(64,56) if bits==64 else (52,32)
    h=read_at(stream,size,offset,header_size)
    fields='<16sHHIQQQIHHHHHH' if bits==64 else '<16sHHIIIIIHHHHHH'
    ident,kind,machine,version,entry,phoff,shoff,flags,ehsize,phsize,phnum,shsize,shnum,shstr=struct.unpack(fields,h)
    if ehsize!=header_size or phsize!=program_size or not 1<=phnum<=1024 or phoff<header_size or version!=1:
        raise FirmwareFormatError('Invalid ELF header/table')
    limit=size if metadata_limit is None else metadata_limit
    if offset+phoff+phnum*phsize>limit:raise FirmwareFormatError('ELF program table outside accessible header')
    table=read_at(stream,size,offset+phoff,phnum*phsize);program=[]
    for i in range(phnum):
        values=struct.unpack_from('<II6Q' if bits==64 else '<8I',table,i*program_size)
        keys=('type','flags','offset','vaddr','paddr','filesz','memsz','align') if bits==64 else ('type','offset','vaddr','paddr','filesz','memsz','flags','align')
        row=dict(zip(keys,values));row['index']=i
        if row['type']==1:
            if row['filesz']>row['memsz'] or row['vaddr']+row['memsz']>1<<bits:
                raise FirmwareFormatError('Invalid ELF load span')
            if metadata_limit is None and offset+row['offset']+row['filesz']>size:
                raise FirmwareFormatError('ELF segment bytes not present')
            align=row['align']
            if align>1 and (align&(align-1) or (row['vaddr']-row['offset'])%align):
                raise FirmwareFormatError('Invalid ELF load alignment')
        program.append(row)
    loads=[r for r in program if r['type']==1]
    return dict(class_bits=bits,endian='little',type=kind,machine=machine,
        architecture={3:'x86',62:'x86-64',183:'AArch64',40:'ARM'}.get(machine,'unknown'),
        entry=entry,program_header_offset=phoff,program_headers=program,
        entry_in_executable_load=any(r['flags']&1 and r['vaddr']<=entry<r['vaddr']+r['memsz'] for r in loads),
        program_headers_only=metadata_limit is not None,
        plaintext_load_bytes_available=metadata_limit is None and bool(loads))


def parse_self(stream,size):
    h=read_at(stream,size,0,32)
    magic,version,mode,endian,attrs,keytype,header,meta,declared,count,flags,reserved=struct.unpack('<IBBBBIHHQHHI',h)
    if magic not in (PUP_MAGIC,0x1d3d154f) or declared>size or not 1<=count<=1024:
        raise FirmwareFormatError('Not a structurally valid SELF')
    elf_at=32+count*32
    if elf_at+52>header or header+meta>declared:raise FirmwareFormatError('SELF header span invalid')
    table=read_at(stream,size,32,count*32);entries=[]
    for i in range(count):
        props,offset,stored,plain=struct.unpack_from('<4Q',table,i*32)
        if offset<header+meta or not stored or offset+stored>declared:raise FirmwareFormatError('SELF segment outside declared file/header')
        entries.append(dict(index=i,properties=props,offset=offset,stored_bytes=stored,decoded_bytes=plain,
            declared_encrypted=bool(props&2),declared_signed=bool(props&4),
            compressed=bool(props&8),segment_index=(props>>20)&0xffff))
    elf=parse_elf(stream,size,elf_at,header)
    extra_at=elf_at+elf['program_header_offset']+len(elf['program_headers'])*56
    extra=None
    if elf['class_bits']==64 and extra_at%16==0 and extra_at+64<=header:
        extra_data=read_at(stream,size,extra_at,64)
        auth,kind,app,fw=struct.unpack_from('<4Q',extra_data)
        extra=dict(authid=auth,type=kind,app_version_raw=app,fw_version_raw=fw,digest_hex=extra_data[32:].hex(),
            interpretation='Raw public SELF exinfo fields, not authenticated firmware identity')
    return dict(magic=hex(magic),version=version,mode=mode,endian=endian,attrs=attrs,key_type=keytype,
        header_bytes=header,metadata_bytes=meta,flags=flags,entries=entries,embedded_elf_offset=elf_at,
        declared_file_bytes=declared,physical_file_bytes=size,trailing_bytes_outside_declared_self=size-declared,
        embedded_elf=elf,extended_info=extra,
        payload_state='Declared encrypted SELF segments; only clear metadata interpreted' if any(e['declared_encrypted'] for e in entries)
            else 'No encryption bit in entries; full ELF reconstruction not performed',
        standalone_plaintext_elf=False,signature_authenticated=False)


def scan_component(path):
    """Magic candidates do not establish a component's identity or bootability."""
    patterns={'ELF':b'\x7fELF','SLB2':b'SLB2','SCE_legacy':b'SCE\0',
        'PUP_or_PS5_SELF':struct.pack('<I',PUP_MAGIC),'firmware_10_60':b'10.60',
        'firmware_13_60':b'13.60','version_prefix_25_01':b'25.01'}
    result={name:dict(count=0,first_offsets=[]) for name in patterns};at=0;tail=b''
    with Path(path).open('rb') as stream:
        while chunk:=stream.read(CHUNK):
            data=tail+chunk;base=at-len(tail)
            for name,pattern in patterns.items():
                pos=data.find(pattern)
                while pos>=0:
                    absolute=base+pos
                    if absolute+len(pattern)>at:
                        result[name]['count']+=1
                        if len(result[name]['first_offsets'])<32:result[name]['first_offsets'].append(absolute)
                    pos=data.find(pattern,pos+1)
            at+=len(chunk);tail=data[-15:]
    return result


def inspect_component(path):
    path=Path(path);size=path.stat().st_size
    result=dict(format='opaque/unsupported',encryption='unknown; entropy or filename alone is insufficient',
        compression='unknown',architecture=None,entry=None,loadable_segments=[],
        dependencies='Not established from accessible metadata',plaintext_executable=False)
    with path.open('rb') as stream:
        prefix=stream.read(min(64,size))
        result['prefix_hex']=prefix[:16].hex()
        if prefix[:4]==struct.pack('<I',PUP_MAGIC) or prefix[:4]==struct.pack('<I',0x1d3d154f):
            try:
                self_info=parse_self(stream,size);elf=self_info['embedded_elf']
                result.update(format='Sony SELF',self=self_info,encryption=self_info['payload_state'],
                    compression='Per-SELF-entry flags only; payload not transformed',architecture=elf['architecture'],
                    entry=elf['entry'],entry_metadata_only=True,
                    loadable_segments=[p for p in elf['program_headers'] if p['type']==1],
                    dependencies='SELF-aware trusted loader/security services; original execution ABI not supplied')
            except FirmwareFormatError as exc:result['format_error']=str(exc)
        elif prefix[:4]==b'\x7fELF':
            try:
                elf=parse_elf(stream,size)
                result.update(format='ELF'+str(elf['class_bits']),elf=elf,architecture=elf['architecture'],entry=elf['entry'],
                    loadable_segments=[p for p in elf['program_headers'] if p['type']==1],
                    encryption='ELF load spans structurally accessible; provenance/signature separate',
                    compression='none at ELF layer',plaintext_executable=elf['plaintext_load_bytes_available'])
            except FirmwareFormatError as exc:result['format_error']=str(exc)
        elif prefix[:4]==b'SLB2':
            try:result.update(format='SLB2',slb2=parse_slb2(stream,size),encryption='Clear directory; nested payload state analyzed separately',compression='none at SLB2 layer')
            except FirmwareFormatError as exc:result['format_error']=str(exc)
        elif prefix[:4]==b'PK\x03\x04':result.update(format='ZIP',encryption='Per-member flags checked before extraction',compression='ZIP methods checked individually')
        elif prefix[3:11]==b'EXFAT   ':result.update(format='exFAT',encryption='Readable filesystem header; file payload protection analyzed separately',compression='none after outer expansion')
        elif prefix[:4] in (b'\x00\x01\x00\x00',b'OTTO'):
            result.update(format='SFNT font',encryption='Structurally accessible font header',compression='none at font layer')
        elif path.name=='index.dat' and size<=65536:
            data=read_at(stream,size,0,size)
            try:
                fields=dict(line.split(': ',1) for line in data.decode('ascii').splitlines() if ': ' in line)
                if re.fullmatch(r'0x[0-9a-fA-F]{8}',fields.get('release','')):
                    allowed=('release','build','security-repository-path','sys-repository-path',
                        'sdk-internal-build-number','middleware-repository-path','middleware-build-number',
                        'vsh-repository-path','vsh-build-number')
                    result.update(format='Sony build metadata (text)',encryption='Readable version/build fields; signature not authenticated',
                        compression='none after filesystem extraction',build_fields={k:fields[k] for k in allowed if k in fields})
            except UnicodeDecodeError:pass
        elif size<=4<<20 and prefix.lstrip().startswith((b'<?xml',b'<')):
            data=read_at(stream,size,0,size)
            try:
                if b'<!DOCTYPE' in data:raise ET.ParseError('External/entity XML declarations not accepted')
                root=ET.fromstring(data)
                result.update(format='XML',encryption='Readable XML',compression='none after outer extraction',
                    xml_root=root.tag,version_fields={e.tag:e.text.strip() for e in root.iter()
                        if e.text and 'version' in e.tag.lower() and len(e.text.strip())<160})
            except ET.ParseError as exc:result['format_error']=str(exc)
        elif size<=1<<20 and prefix.lstrip().startswith((b'{',b'[')):
            try:
                value=json.loads(read_at(stream,size,0,size))
                result.update(format='JSON',encryption='Readable JSON',compression='none after outer extraction',
                    json_keys=sorted(value) if isinstance(value,dict) else None)
            except (ValueError,UnicodeDecodeError) as exc:result['format_error']=str(exc)
        elif prefix.startswith(b'SonyInteractiveEntertainmentLLC'):
            result.update(format='Sony-labelled disk metadata',encryption='Readable identifier; remaining layout not interpreted')
        elif prefix[:4]==bytes.fromhex('e4db7c02'):
            result.update(format='Secure-loader-labelled container (unsupported)',
                encryption='Unknown payload protection; clear prefix does not establish plaintext code')
    result['signature_scan']=scan_component(path)
    return result


def extract_nested(writer,record,records,depth=0):
    if depth>=6:raise FirmwareFormatError('Nested container depth limit')
    if len(records)>32768:raise FirmwareFormatError('Component count limit')
    path=writer.root/record['path'];kind=record['analysis']['format']
    base='nested/'+record['path'].replace('/','__')
    def visit(child):
        try:extract_nested(writer,child,records,depth+1)
        except (FirmwareFormatError,zipfile.BadZipFile,NotImplementedError) as exc:
            # Preserve the unsupported child and continue independent siblings.
            child['nested_extraction_error']=str(exc)
    if kind=='SLB2':
        with path.open('rb') as stream:
            for e in record['analysis']['slb2']['entries']:
                child=writer.write(base+'/'+safe_relative(e['name']),copy_chunks(stream,record['bytes'],e['offset'],e['size']),e['size'])
                child.update(parent=record['path'],parent_offset=e['offset'],transform='SLB2 byte-range copy')
                child['analysis']=inspect_component(writer.root/child['path']);records.append(child)
                visit(child)
    elif kind=='ZIP':
        with zipfile.ZipFile(path) as archive:
            members=archive.infolist()
            if len(members)>8192:raise FirmwareFormatError('ZIP member count limit')
            names=set()
            for member in members:
                name=member.filename.rstrip('/') if member.is_dir() else member.filename
                safe_relative(name)
                if name.casefold() in names:raise FirmwareFormatError('Duplicate ZIP member path')
                names.add(name.casefold())
                if stat.S_ISLNK(member.external_attr>>16):raise FirmwareFormatError('ZIP symlink refused')
                if member.flag_bits&1:raise FirmwareFormatError('Protected ZIP member; no decryption')
                if member.compress_type not in (zipfile.ZIP_STORED,zipfile.ZIP_DEFLATED):raise FirmwareFormatError('Unsupported ZIP compression method')
                if member.file_size>64<<20:raise FirmwareFormatError('ZIP member expansion limit')
            for member in members:
                if member.is_dir():continue
                with archive.open(member) as stream:
                    # ZipExtFile verifies the CRC when read through EOF.
                    def chunks():
                        while data:=stream.read(CHUNK):yield data
                    child=writer.write(base+'/'+member.filename,chunks(),member.file_size)
                child.update(parent=record['path'],parent_offset=None,zip_local_header_offset=member.header_offset,
                    transform='ZIP stored/deflate extraction',zip_crc32=member.CRC,zip_crc_verified=True)
                child['analysis']=inspect_component(writer.root/child['path']);records.append(child)
                visit(child)
    elif kind=='exFAT':
        reader=ExfatReader(path);files=reader.files()
        for f in files:safe_relative(f['name'])
        record['analysis']['exfat']=reader.metadata
        for f in files:
            child=writer.write(base+'/'+f['name'],reader.read_extents(f['extents'],f['bytes']),f['bytes'])
            child.update(parent=record['path'],parent_offset=None,transform='Verified exFAT allocated extents; no mount/decryption',
                filesystem_path=f['name'],filesystem_extents=f['extents'],
                entry_set_checksum_verified=f['entry_set_checksum_verified'],
                declared_data_bytes=f['declared_data_bytes'],
                unavailable_uninitialized_tail_bytes=f['unavailable_uninitialized_tail_bytes'])
            child['analysis']=inspect_component(writer.root/child['path']);records.append(child)
            visit(child)


def analyze_pup_components(input_path,output_root,expected_hash=None,expected_size=None,max_output_bytes=8<<30):
    input_path=Path(input_path).resolve(strict=True);output_root=Path(output_root).resolve()
    if input_path.is_relative_to(output_root):raise FirmwareFormatError('Extraction root may not contain the original input')
    before=input_path.stat();digest=file_hash(input_path)
    if expected_hash and digest!=expected_hash:raise FirmwareFormatError('Primary input SHA-256 mismatch')
    if expected_size is not None and before.st_size!=expected_size:raise FirmwareFormatError('Primary input size mismatch')
    with input_path.open('rb') as stream:
        header=parse_accessible_pup(stream,before.st_size)
        # Validate tables before writing any component.
        plans={s['index']:block_plan(stream,before.st_size,s,header['segments'][s['table_index']])
            for s in header['segments'] if s['blocked']}
        writer=SafeOutput(output_root,max_output_bytes);records=[];errors=[]
        for s in header['segments']:
            index=s['index'];label=LABELS.get(s['id'],'unknown.bin')
            if s['special']:folder='special';label='watermark-or-signature.bin'
            elif s['table']:folder='tables';label='block-table.bin'
            else:folder='components'
            name=f"{folder}/seg-{index:03d}-id-{s['id']:03x}-{label}"
            raw_name='stored/'+name.split('/')[-1]+'.stored' if s['compressed'] else name
            raw=writer.write(raw_name,copy_chunks(stream,before.st_size,s['offset'],s['stored_bytes']),s['stored_bytes'])
            raw.update(parent=str(input_path),parent_offset=s['offset'],transform='PUP stored byte-range copy',
                segment_index=index,segment_id=s['id'],name_basis='Pinned public-tool ID map; not content authentication',
                descriptor_encryption_bit=bool(s['flags']&2),descriptor_flags_retained=True)
            raw['analysis']=inspect_component(output_root/raw['path']);records.append(raw)
            final=raw;stats=[]
            if s['compressed']:
                def decoded():
                    blocks=plans.get(index,[dict(relative=0,stored_bytes=s['stored_bytes'],payload_bytes=s['stored_bytes'],
                        expected_bytes=s['decoded_bytes'],compressed=True,index=0)])
                    for block in blocks:
                        if block['compressed']:
                            state=dict(block=block['index']);stats.append(state)
                            yield from inflate_chunks(stream,before.st_size,s['offset']+block['relative'],
                                block['payload_bytes'],block['expected_bytes'],state)
                        else:yield from copy_chunks(stream,before.st_size,s['offset']+block['relative'],block['stored_bytes'])
                try:
                    final=writer.write(name,decoded(),s['decoded_bytes'])
                    final.update(parent=raw['path'],parent_offset=None,transform='Validated zlib/block expansion; no decryption',
                        segment_index=index,segment_id=s['id'],compression_blocks=stats,
                        outer_descriptor_encryption_bit_not_a_post_decryption_test=True)
                    final['analysis']=inspect_component(output_root/final['path']);records.append(final)
                except FirmwareFormatError as exc:
                    errors.append(dict(segment=index,operation='decompression',error=str(exc)));continue
            try:extract_nested(writer,final,records)
            except (FirmwareFormatError,zipfile.BadZipFile,NotImplementedError) as exc:
                errors.append(dict(component=final['path'],operation='nested extraction',error=str(exc)))
    after=input_path.stat();after_hash=file_hash(input_path)
    if digest!=after_hash or before.st_size!=after.st_size or before.st_mtime_ns!=after.st_mtime_ns:
        raise FirmwareFormatError('Original input changed during read-only analysis')
    kernels=[r for r in records if r.get('segment_id')==5 and not r['path'].startswith('stored/')]
    plaintext_kernel=any(r['analysis']['format']=='ELF64' and r['analysis']['plaintext_executable'] for r in kernels)
    self_records=[r for r in records if r['analysis']['format']=='Sony SELF']
    errors.extend(dict(component=r['path'],operation='nested extraction',error=r['nested_extraction_error'])
        for r in records if 'nested_extraction_error' in r)
    return dict(schema='ps5lab-firmware-components-v1',input=dict(path=str(input_path),bytes=before.st_size,
        sha256_before=digest,sha256_after=after_hash,original_unchanged=True,
        mtime_ns_before=before.st_mtime_ns,mtime_ns_after=after.st_mtime_ns,
        provenance='User-supplied local file; original acquisition/decryption transcript and Sony signature not independently verified'),
        pup=header,components=records,errors=errors,extracted_files=len(records),extracted_bytes=writer.total,
        format_counts=dict(sorted(Counter(r['analysis']['format'] for r in records).items())),
        kernel_candidates=[r['path'] for r in kernels],plaintext_kernel_found=plaintext_kernel,
        standalone_plaintext_elfs=[r['path'] for r in records if r['analysis']['plaintext_executable']],
        self_headers_readable=len(self_records),original_loader_contract_available=False,
        internal_version_metadata=[dict(path=r['path'],fields=r['analysis']['build_fields']) for r in records if 'build_fields' in r['analysis']],
        boot_experiment_justified=False,sony_execution_performed=False,remaining_components_decrypted=False,
        boot_blockers=['No verified original CPU/loader handoff contract for this 10.60 input',
            'No complete authenticated plaintext kernel identified' if not plaintext_kernel else 'Kernel image alone does not establish loader state',
            'No original memory map/boot parameters or platform service contract supplied',
            'Protected/opaque components are preserved as data, not decrypted or executed'],
        decision='NO_GO',signature_authentication_performed=False)
