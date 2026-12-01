"""Structural envelope shared by existing secure-loader-labelled artifacts.

Only the magic and two self-consistent extent words are interpreted. This is
not a signature verifier, decrypter, CPU detector, or executable image loader.
"""
import struct

MAGIC=bytes.fromhex('e4db7c02')


def parse_envelope(data,offset=0,*,exact=False):
    if type(offset) is not int or offset<0 or offset+32>len(data):
        raise ValueError('Truncated envelope header')
    if data[offset:offset+4]!=MAGIC:raise ValueError('Unknown envelope family')
    words=struct.unpack_from('<8I',data,offset)
    header,opaque_word,payload=words[1:4]
    if header!=0x400 or opaque_word!=0xb0 or payload==0:
        raise ValueError('Unsupported observed envelope layout')
    end=offset+header+payload
    if end>len(data) or exact and end!=len(data):raise ValueError('Envelope extent outside supplied bytes')
    return dict(offset=offset,header_bytes=header,payload_bytes=payload,end=end,
        opaque_header_word=opaque_word,other_header_words=list(words[4:]),
        executable_architecture=None,payload_protection='unknown',
        structural_match_only=True,signature_authenticated=False,boot_handoff_verified=False)
