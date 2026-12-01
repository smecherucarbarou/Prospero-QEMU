"""Bounded Globe flag-0x10 membership model and offline initial SYSINIT plan.

The selector/ranges must be recovered from original evidence by the caller.
No callback is executed, and no late dynamic registration is predicted.
"""
from .sony_sysinit import native_sort

MASK=(1<<64)-1


def dispatcher_cursor_globals(instruction):
    """Decode cursor sources, avoiding hand-transcribed absolute addresses."""
    from capstone.x86 import X86_OP_MEM,X86_REG_RIP
    sites=dict(current_start_global=0xffffffff8074c07d,current_end_global=0xffffffff8074c089,
        pending_start_global=0xffffffff8074c1ac,pending_end_global=0xffffffff8074c1dc)
    globals_={};evidence={}
    for name,at in sites.items():
        i=instruction(at)
        if i.address!=at or i.mnemonic!='mov' or len(i.operands)!=2:
            raise ValueError('Cursor source instruction differs')
        memory=i.operands[1]
        if memory.type!=X86_OP_MEM or memory.mem.base!=X86_REG_RIP or memory.size!=8:
            raise ValueError('Cursor source is not a RIP-relative qword')
        globals_[name]=(i.address+i.size+memory.mem.disp)&MASK
        evidence[name]=dict(rip=i.address,bytes_hex=i.bytes.hex(),assembly=i.mnemonic+' '+i.op_str)
    return globals_,evidence


def _u64(value):
    if type(value) is not int or not 0<=value<=MASK:raise ValueError('Expected unsigned 64-bit value')
    return value


def descriptor_membership(address,size,selector,ranges_by_selector):
    """Literal unsigned CMP and wrapping LEA semantics for EDI=0x10.

    None means evidence is incomplete. The range check alone is not ownership
    proof; in particular it must not be used to approve wrapping allocations.
    """
    address=_u64(address);size=_u64(size)
    if selector is None:return None
    if type(selector) is not int or not 0<=selector<1<<32:raise ValueError('Invalid selector DWORD')
    if not 1<=selector<=5:return False
    ranges=ranges_by_selector.get(selector)
    if ranges is None:return None
    end=(address+size)&MASK;unknown=False
    for pair in ranges:
        if len(pair)!=2:raise ValueError('Expected lower/upper bound pair')
        lower,upper=pair
        if lower is not None and address<_u64(lower):continue
        if upper is not None and end>_u64(upper):continue
        if lower is None or upper is None:unknown=True
        else:return True
    return None if unknown else False


def initial_plan(rows,selector,ranges_by_selector):
    """Filter first, then reproduce the native exchange sort and callback ABI.

    Produces a plan only if every predicate is known. Missing inputs never
    silently become rejected descriptors or executable tasks.
    """
    decisions=[];retained=[];seen=set()
    for row in rows:
        ordinal=row['ordinal']
        if ordinal in seen:raise ValueError('Duplicate descriptor ordinal')
        seen.add(ordinal)
        address=_u64(row['descriptor'])
        if address+40>1<<64:raise ValueError('Descriptor storage wraps; cannot certify a plan')
        for key in ('subsystem','order'):
            if type(row[key]) is not int or not 0<=row[key]<1<<32:raise ValueError('Invalid descriptor DWORD')
        decision=descriptor_membership(address,40,selector,ranges_by_selector)
        decisions.append(dict(ordinal=ordinal,retained=decision))
        if decision is True:retained.append(dict(row))
    unresolved=sorted(r['ordinal'] for r in decisions if r['retained'] is None)
    if unresolved:
        return dict(complete=False,unknown_ordinals=unresolved,decisions=decisions,
            ordered_ordinals=None,callbacks=None,original_callbacks_executed=0)
    ordered=native_sort(retained);callbacks=[]
    for row in ordered:
        if row['subsystem']<2:continue
        function=row['primary'] or row['alternate']
        argument=row['primary_argument'] if row['primary'] else row['alternate_argument']
        if not function or not row['callback_valid']:raise ValueError('Invalid retained callback')
        _u64(function);_u64(argument)
        callbacks.append(dict(ordinal=row['ordinal'],descriptor=row['descriptor'],
            subsystem=row['subsystem'],order=row['order'],function=function,argument=argument,
            callback_kind='primary' if row['primary'] else 'alternate',executed=False))
    return dict(complete=True,unknown_ordinals=[],decisions=decisions,
        retained_ordinals=[r['ordinal'] for r in retained],
        rejected_ordinals=[r['ordinal'] for r in decisions if r['retained'] is False],
        ordered_ordinals=[r['ordinal'] for r in ordered],callbacks=callbacks,
        completion_write=dict(offset=0,value=1,only_after_callback_returns=True),
        dynamic_registration='Pending-set replacement causes refilter/resort; not predicted by this initial plan',
        original_callbacks_executed=0,main_must_return_before_dispatch=True)
