"""Transactional RELATIVE relocation of declared data spans, never a header repair.

The default requires full destination coverage. The explicitly named analysis
mode can materialize only the declared segments and returns an incomplete
image. It has no QEMU launcher and never maps or initializes an unknown suffix.
"""
import hashlib
import struct

from .boot_ownership import disjoint_ranges

MASK=(1<<64)-1


def canonical(address):
    return 0<=address<0x800000000000 or 0xffff800000000000<=address<1<<64


def relocation_plan(contract,data,bias=0,occupied=()):
    if contract.get('sha256') and hashlib.sha256(data).hexdigest()!=contract['sha256']:
        raise ValueError('ELF bytes do not match parsed contract')
    if not isinstance(bias,int) or bias%4096:
        raise ValueError('Load bias must be an explicit page-aligned integer')
    loads=[s for s in contract['program_headers'] if s['type']==1]
    if not loads:raise ValueError('Declared PT_LOAD ownership required')
    disjoint_ranges([dict(start=s['vaddr'],end=s['vaddr']+s['memsz'],role=f"PT_LOAD {s['index']}") for s in loads])
    disjoint_ranges(occupied)
    for s in loads:
        if s['filesz']>s['memsz'] or s['offset']<0 or s['offset']+s['filesz']>len(data):
            raise ValueError('Invalid declared source span')
        a=s['vaddr']+bias;b=a+s['memsz']
        if not canonical(a) or not canonical(b-1) or a>=b or b>1<<64 or (a<0x800000000000 and b>0x800000000000):
            raise ValueError('Relocated segment wraps or crosses canonical hole')
    records=[];writes=[]
    for n,r in enumerate(contract['relocations']):
        if r['type']!=8 or r['symbol']!=0:
            raise ValueError('Unsupported relocation; no partial transaction')
        link=r['target'];target=link+bias
        if not 0<=link<link+8<=1<<64 or not canonical(target) or not canonical(target+7) or target+8>1<<64:
            raise ValueError('Relocation destination wraps or is noncanonical')
        if any(target<o['end'] and o['start']<target+8 for o in occupied):
            raise ValueError('Relocation overlaps another memory owner')
        owners=[s for s in loads if s['vaddr']<=link and link+8<=s['vaddr']+s['memsz']]
        if len(owners)>1:raise ValueError('Ambiguous relocation ownership')
        s=owners[0] if owners else None
        if s and s['flags']&1:raise ValueError('Executable relocation is outside data-only scope')
        value=(r['addend']+bias)&MASK
        row=dict(ordinal=n,link_target=link,runtime_target=target,value=value,
                 owner_segment=None if s is None else s['index'],covered=s is not None)
        if s:
            offset=link-s['vaddr'];available=max(0,min(8,s['filesz']-offset))
            original=data[s['offset']+offset:s['offset']+offset+available]+bytes(8-available)
            row.update(segment_offset=offset,original_hex=original.hex(),
                replacement_hex=struct.pack('<Q',value).hex(),
                source_kind='file' if available==8 else 'zero-fill' if available==0 else 'file/zero-fill boundary',
                changes_bytes=original!=struct.pack('<Q',value))
        records.append(row);writes.append(dict(start=target,end=target+8,role='RELA '+str(n)))
    disjoint_ranges(writes)
    external=[r for r in records if not r['covered']]
    return dict(schema='declared-relative-relocation-plan-v1',source_sha256=hashlib.sha256(data).hexdigest(),
        bias=bias,total=len(records),covered=len(records)-len(external),unresolved=len(external),
        complete=not external,records=records,changes_bytes=sum(r.get('changes_bytes',False) for r in records),
        external_memory_created=False,headers_changed=False,instruction_bytes_changed=False)


class DeclaredRelocationImage:
    def __init__(self,contract,data,*,bias=0,scope='complete',occupied=()):
        if scope not in ('complete','declared-only-analysis'):
            raise ValueError('Explicit relocation scope required')
        plan=relocation_plan(contract,data,bias,occupied)
        if scope=='complete' and not plan['complete']:
            raise ValueError('Incomplete relocation contract: external destinations remain')
        loads=[s for s in contract['program_headers'] if s['type']==1]
        if sum(s['memsz'] for s in loads)>128<<20:
            raise ValueError('Derived image exceeds bounded analysis budget')
        # All validation precedes the first write to a new private bytearray.
        images={s['index']:bytearray(data[s['offset']:s['offset']+s['filesz']])+bytearray(s['memsz']-s['filesz']) for s in loads}
        for r in plan['records']:
            if r['covered']:
                at=r['segment_offset'];images[r['owner_segment']][at:at+8]=bytes.fromhex(r['replacement_hex'])
        self.plan=plan;self.loads=loads;self.bias=bias
        self.images={n:bytes(b) for n,b in images.items()}
        self.runtime_compatible=False # This class establishes data relocation only.

    def read(self,address,size):
        if not isinstance(size,int) or size<1 or size>1<<20:
            raise ValueError('Unbounded derived-image read')
        for s in self.loads:
            start=s['vaddr']+self.bias
            if start<=address and address+size<=start+s['memsz']:
                return self.images[s['index']][address-start:address-start+size]
        raise ValueError('Read outside declared relocated segment')
