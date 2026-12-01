"""Read-only evidence for opaque boot files; statistics never certify code/crypto.

Framed compression probes validate EOF/checksums within explicit resource caps.
No guessed raw-deflate offsets, decryption, byte rewriting, loading or execution.
"""
import bz2
from collections import Counter,defaultdict
import hashlib
import lzma
import math
from pathlib import Path
import re
import struct
import zlib
from .firmware import FirmwareFormatError,read_at
from .firmware_components import file_hash,parse_elf,inspect_component

SIGNATURES={'ELF':b'\x7fELF','PS5_SELF_or_PUP':bytes.fromhex('5414f5ee'),
    'PS4_SELF':bytes.fromhex('4f153d1d'),'SCE':b'SCE\0','SLB2':b'SLB2',
    'gzip':b'\x1f\x8b\x08','xz':bytes.fromhex('fd377a585a00'),'bzip2':b'BZh',
    'zstd':bytes.fromhex('28b52ffd'),'lz4_frame':bytes.fromhex('04224d18'),
    'ZIP':b'PK\x03\x04','DOS_MZ':b'MZ','GPT':b'EFI PART','exFAT':b'EXFAT   ',
    'secure_container_prefix':bytes.fromhex('e4db7c02')}
KEYWORDS={k:k.encode() for k in ('FreeBSD','kernel','releases/','Sony','sceSbl','amd64','10.60','13.60')}
KEYWORDS.update({k+'_utf16le':k.encode('utf-16le') for k in ('FreeBSD','kernel','10.60')})


def entropy(counts):
    n=sum(counts)
    return -sum(c/n*math.log2(c/n) for c in counts if c) if n else 0.0


def compression_probe(path,offset,kind,input_limit=65536,output_limit=1<<20):
    path=Path(path);size=path.stat().st_size
    if offset<0 or offset>=size:raise ValueError('Probe offset outside file')
    with path.open('rb') as f:f.seek(offset);data=f.read(min(input_limit,size-offset))
    result=dict(offset=offset,kind=kind,input_cap=input_limit,output_cap=output_limit,
        bytes_examined=len(data),plaintext_output_written=False)
    if kind=='zlib' and len(data)>=2 and ((data[0]<<8)|data[1])%31==0 and data[1]&0x20:
        return dict(**result,status='PRESET_DICTIONARY_REQUIRED_UNRESOLVED')
    try:
        if kind in ('zlib','gzip'):
            decoder=zlib.decompressobj(15 if kind=='zlib' else 31)
            output=decoder.decompress(data,output_limit+1)
        elif kind=='bzip2':
            decoder=bz2.BZ2Decompressor();output=decoder.decompress(data,max_length=output_limit+1)
        elif kind=='xz':
            decoder=lzma.LZMADecompressor(format=lzma.FORMAT_XZ,memlimit=64<<20)
            output=decoder.decompress(data,max_length=output_limit+1)
        else:return dict(**result,status='UNSUPPORTED_FRAME_VALIDATOR')
        if len(output)>output_limit:return dict(**result,status='OUTPUT_LIMIT_UNRESOLVED')
        if not decoder.eof:return dict(**result,status='EOF_NOT_REACHED_WITHIN_CAP_UNRESOLVED',output_bytes=len(output))
        return dict(**result,status='VERIFIED_FRAMED_STREAM',consumed_bytes=len(data)-len(decoder.unused_data),
            output_bytes=len(output),output_sha256=hashlib.sha256(output).hexdigest(),checksum_valid=True)
    except (zlib.error,lzma.LZMAError,OSError,EOFError,ValueError) as exc:
        return dict(**result,status='INVALID_FRAME_OR_CHECKSUM',error_type=type(exc).__name__)


def profile_binary(path,window_bytes=262144,probe_cap=256):
    path=Path(path).resolve(strict=True);before=path.stat();size=before.st_size
    if not size or window_bytes<4096 or window_bytes>4<<20 or not 0<=probe_cap<=1024:
        raise ValueError('Invalid profile bounds')
    original=file_hash(path);counts=[0]*256;windows=[];page_groups=defaultdict(list);zero_pages=0
    patterns={**SIGNATURES,**KEYWORDS}
    hits={name:dict(count=0,first_offsets=[]) for name in patterns};zlib_hits=dict(count=0,first_offsets=[])
    probes=[];tail=b'';at=0
    with path.open('rb') as stream:
        while block:=stream.read(window_bytes):
            histogram=Counter(block)
            for byte,n in histogram.items():counts[byte]+=n
            windows.append(dict(offset=at,bytes=len(block),entropy_bits_per_byte=entropy(list(histogram.values())),
                sha256=hashlib.sha256(block).hexdigest(),zero_bytes=histogram.get(0,0)))
            for i in range(0,len(block),4096):
                page=block[i:i+4096]
                if not any(page):zero_pages+=1
                page_groups[(len(page),hashlib.sha256(page).hexdigest())].append(at+i)
            data=tail+block;base=at-len(tail)
            for name,pattern in patterns.items():
                pos=data.find(pattern)
                while pos>=0:
                    absolute=base+pos
                    if absolute+len(pattern)>at:
                        hits[name]['count']+=1
                        cap=1024 if name=='DOS_MZ' else 32
                        if len(hits[name]['first_offsets'])<cap:hits[name]['first_offsets'].append(absolute)
                    pos=data.find(pattern,pos+1)
            # RFC 1950 CMF/FLG constraints. Random bytes often satisfy these;
            # count every overlapping candidate, probe only a stated prefix.
            for match in re.finditer(rb'[\x08\x18\x28\x38\x48\x58\x68\x78]',data[:-1]):
                i=match.start();absolute=base+i
                if absolute+2<=at or ((data[i]<<8)|data[i+1])%31:continue
                zlib_hits['count']+=1
                if len(zlib_hits['first_offsets'])<32:zlib_hits['first_offsets'].append(absolute)
                if len(probes)<probe_cap:probes.append(absolute)
            tail=data[-32:];at+=len(block)
        head=read_at(stream,size,0,min(128,size));foot=read_at(stream,size,max(0,size-128),min(128,size))
    validations=[]
    with path.open('rb') as stream:
        for offset in hits['ELF']['first_offsets']:
            try:
                elf=parse_elf(stream,size,offset)
                validations.append(dict(offset=offset,metadata_valid=True,elf=elf,
                    independently_bound_file=offset==0,
                    limitation='Embedded program metadata does not authenticate enclosing payload layout'))
            except FirmwareFormatError as exc:validations.append(dict(offset=offset,metadata_valid=False,error=str(exc)))
        pe=[]
        for offset in hits['DOS_MZ']['first_offsets']:
            valid=False
            try:
                h=read_at(stream,size,offset,64);next_header=struct.unpack_from('<I',h,60)[0]
                valid=64<=next_header<=1<<20 and read_at(stream,size,offset+next_header,4)==b'PE\0\0'
            except FirmwareFormatError:pass
            pe.append(dict(offset=offset,pe_signature_and_pointer_valid=valid))
    framed=[compression_probe(path,offset,'zlib') for offset in probes]
    for kind in ('gzip','xz','bzip2'):
        framed.extend(compression_probe(path,offset,kind) for offset in hits[kind]['first_offsets'])
    header=inspect_component(path)
    standalone=header['format'] in ('ELF32','ELF64') and header['plaintext_executable']
    verified=sum(p['status']=='VERIFIED_FRAMED_STREAM' for p in framed)
    after_hash=file_hash(path);after=path.stat()
    if original!=after_hash or before.st_mtime_ns!=after.st_mtime_ns or size!=after.st_size:
        raise ValueError('Input changed during read-only profiling')
    expected=size/256
    return dict(schema='ps5lab-readonly-binary-profile-v1',path=str(path),bytes=size,sha256=original,
        sha256_after=after_hash,original_unchanged=True,header_hex=head.hex(),footer_hex=foot.hex(),
        footer_offset=size-len(foot),window_bytes=window_bytes,windows=windows,
        byte_histogram=counts,global_entropy_bits_per_byte=entropy(counts),
        uniform_chi_square_statistic=sum((c-expected)**2/expected for c in counts),
        printable_ascii_byte_fraction=sum(counts[32:127])/size,
        window_entropy_min=min(w['entropy_bits_per_byte'] for w in windows),
        window_entropy_max=max(w['entropy_bits_per_byte'] for w in windows),
        zero_4k_page_records=zero_pages,
        duplicate_4k_groups=[dict(bytes=n,sha256=h,offsets=offsets) for (n,h),offsets in sorted(page_groups.items()) if len(offsets)>1],
        signature_hits={k:hits[k] for k in SIGNATURES},metadata_keyword_hits={k:hits[k] for k in KEYWORDS},
        expected_signature_hits_under_iid_uniform_model={k:max(0,size-len(v)+1)/(256**len(v)) for k,v in SIGNATURES.items()},
        elf_metadata_candidates=validations,pe_signature_candidates=pe,
        zlib_cmf_flg_candidates=zlib_hits,compression_probes=framed,verified_framed_streams=verified,
        probe_scope=dict(zlib_probe_cap=probe_cap,zlib_probed=len(probes),
            unprobed_zlib_candidates=zlib_hits['count']-len(probes),other_signature_offset_cap=32,dos_mz_offset_cap=1024),
        header_format=header['format'],standalone_elf_layout_verified=bool(standalone),
        encryption_identified=False,instruction_stream_identified=False,boot_contract_verified=False,
        interpretation='Unknown unless a validated format establishes more; entropy, signatures and successful x86 decoding alone do not certify encryption, plaintext code, completeness or a boot contract',
        operations=dict(executed=False,decrypted=False,source_bytes_modified=0))
