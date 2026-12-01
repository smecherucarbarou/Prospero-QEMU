"""Parse the 40-byte descriptor consumed by Globe's original SYSINIT walker.

The alternate callback at +0x18 and its argument at +0x20 are established by
the Sony instructions, not imported from FreeBSD's shorter public struct.
No callback is run; the native eligibility predicate remains unresolved.
"""
import struct


def parse_sysinit(read,executable,start,end,*,strict=True):
    if start%8 or end%8 or not 0<end-start<=8192*8:
        raise ValueError('Invalid bounded SYSINIT pointer array')
    rows=[]
    for ordinal,slot in enumerate(range(start,end,8)):
        descriptor=struct.unpack('<Q',read(slot,8))[0]
        subsystem,order,primary,arg,alternate,arg2=struct.unpack('<II4Q',read(descriptor,40))
        function=primary or alternate
        argument=arg if primary else arg2
        eligible_class=subsystem>=2
        valid=bool(function and executable(function))
        if strict and eligible_class and not valid:
            raise ValueError('SYSINIT callback is null or outside original executable span')
        rows.append(dict(ordinal=ordinal,slot=slot,descriptor=descriptor,subsystem=subsystem,order=order,
            primary=primary,primary_argument=arg,alternate=alternate,alternate_argument=arg2,
            function=function,argument=argument,callback_kind='primary' if primary else 'alternate',
            callback_valid=valid,native_subsystem_skip=subsystem<2,
            native_filter_result='unknown; eligibility predicate has not executed',executed=False))
    return rows


def native_sort(rows,*,receipt=None):
    """Literal exchange-loop ordering at 8074C128..8074C165.

    Ties are deliberately not replaced with a Python stable-sort assumption.
    This is the unfiltered initial set; the real kernel can filter/add entries.
    """
    ordered=list(rows);events=2;comparisons=swaps=0;written=set();last=None
    for i in range(len(ordered)):
        events+=3
        if i==len(ordered)-1:
            events+=3;continue
        events+=2
        for j in range(i+1,len(ordered)):
            a,b=ordered[i],ordered[j]
            comparisons+=1;events+=5;ecx=b['subsystem']
            if a['subsystem']>=b['subsystem']:
                events+=1
                if a['subsystem']==b['subsystem']:
                    events+=3;ecx=a['order']
                    if a['order']<=b['order']:events+=1
            if (a['subsystem'],a['order'])>(b['subsystem'],b['order']):
                ordered[i],ordered[j]=b,a
                events+=2;swaps+=1;written.update((i,j))
            events+=3;last=(a,b,ecx)
        events+=3
    if receipt is not None:
        receipt.update(events=events,comparisons=comparisons,swaps=swaps,written_positions=sorted(written),last=last)
    return ordered
