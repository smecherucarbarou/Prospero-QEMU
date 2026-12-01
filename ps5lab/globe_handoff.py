"""Scalar bootstrap contract recovered from original Globe consumers.

Names describe observable arithmetic, not original Sony C symbol names.
The laboratory values are derived from our map, never claimed as captured ABI.
"""
import struct
from .globe_entry_probe import TABLES,NX,walk

MASK=(1<<64)-1
LOW_FIELDS=(0x9bf4c,0x9bf54,0x9b6f4)
LOW_PAGE=0x9b000


def window_base(word):
    selector=(0x1fe+(word>>30))&0xffffffff
    return (((selector|0xfffffffffffffe00)<<30)&MASK),selector


def physical_to_kernel(address,window_word,physical_delta):
    base,_=window_base(window_word)
    return (base+address-physical_delta)&MASK


def kernel_to_physical(address,window_word,physical_delta):
    base,_=window_base(window_word)
    return (address-base+physical_delta)&MASK


def laboratory_words(plan):
    # Link addresses are in the -2 GiB window: choose its known selector.
    window_word=0
    base,selector=window_base(window_word)
    segments=plan['segments']
    deltas={s['staging_physical']-(s['link_vaddr']-base) for s in segments}
    if len(deltas)!=1:raise ValueError('Non-affine physical map cannot use this contract')
    delta=deltas.pop()
    if not 0<=delta<1<<64:raise ValueError('Invalid physical delta')
    for s in segments:
        for offset in (0,s['memory_bytes']-1):
            va=s['link_vaddr']+offset;pa=s['staging_physical']+offset
            if physical_to_kernel(pa,window_word,delta)!=va or kernel_to_physical(va,window_word,delta)!=pa:
                raise ValueError('Kernel/physical map inconsistent')
    return dict(window_word=window_word,placement_component=0,physical_delta=delta,
        selector=selector,kernel_window_base=base,
        placement_reason='No virtual relocation/placement slide is applied in this experiment; both placement components are an explicit zero-coordinate laboratory choice.',
        authentic_sony_values=False)


def low_page(words):
    data=bytearray(4096)
    for at,key in zip(LOW_FIELDS,('window_word','placement_component','physical_delta')):
        value=words[key]
        if not 0<=value<=MASK:raise ValueError('Low-field qword out of range')
        struct.pack_into('<Q',data,at-LOW_PAGE,value)
    return bytes(data)


def add_low_mapping(tables,mapping):
    """Add one explicit NX page to an existing empty low-memory PTE."""
    if walk(tables,LOW_PAGE)['present'] or LOW_PAGE in mapping:raise ValueError('Low page already owned')
    blob=bytearray(tables);current=TABLES
    for shift in (39,30,21):
        off=current-TABLES+((LOW_PAGE>>shift)&511)*8
        entry=struct.unpack_from('<Q',blob,off)[0]
        if not entry&1 or entry&128:raise ValueError('Expected existing 4 KiB low-page tables')
        current=entry&0x000ffffffffff000
    off=current-TABLES+((LOW_PAGE>>12)&511)*8
    if struct.unpack_from('<Q',blob,off)[0]:raise ValueError('Nonempty PTE')
    struct.pack_into('<Q',blob,off,LOW_PAGE|3|NX)
    newmap=dict(mapping);newmap[LOW_PAGE]=dict(pa=LOW_PAGE,writable=True,executable=False,role='Three explicit laboratory bootstrap qwords; all other low-page reads forbidden')
    if walk(blob,LOW_FIELDS[0])['physical']!=LOW_FIELDS[0]:raise ValueError('Low alias differs')
    return bytes(blob),newmap
