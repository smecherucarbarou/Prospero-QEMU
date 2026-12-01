"""Independent captured-memory x86-64 walker, not a page-table builder.

Scope: long-mode 4/5-level paging, 4K/2M/1G leaves, P/RW/US/NX/WP.
SMEP/SMAP/PKU/PKS need additional state and are explicitly refused.
Physical translation never implies RAM backing, allocation ownership or data
authenticity. Missing capture bytes never become a fabricated zero entry.
"""
import struct

MASK=(1<<64)-1
ADDRESS_MASK=((1<<52)-1)&~4095
NX=1<<63


class CaptureMissing(ValueError):pass


class PhysicalCapture:
    def __init__(self,regions):
        self.regions=sorted(regions)
        for (a,raw),(b,other) in zip(self.regions,self.regions[1:]):
            if a+len(raw)>b:raise ValueError('Overlapping physical capture regions')
    def read(self,address,size):
        for start,raw in self.regions:
            if start<=address and address+size<=start+len(raw):return raw[address-start:address-start+size]
        raise CaptureMissing(f'Physical bytes not captured: {address:#x}+{size:#x}')


def canonical(address,bits=48):
    if not isinstance(address,int) or not 0<=address<=MASK:return False
    low=address&((1<<bits)-1)
    expected=low|((MASK^((1<<bits)-1)) if low&(1<<(bits-1)) else 0)
    return address==expected


def geometry(state,physical_bits,*,supervisor_only=False):
    if not 12<=physical_bits<=52:raise ValueError('Unsupported MAXPHYADDR')
    if not state['cr0']&(1<<31) or not state['cr0']&1 or not state['cr4']&(1<<5) or state['efer']&0x500!=0x500:
        raise ValueError('Long-mode paging not established by captured control registers')
    if state['cr4']&((1<<22)|(1<<24)) or (not supervisor_only and state['cr4']&((1<<20)|(1<<21))):
        raise ValueError('SMEP/SMAP/PKU/PKS not admitted without their full access state')
    bits=57 if state['cr4']&(1<<12) else 48
    shifts=[48,39,30,21,12] if bits==57 else [39,30,21,12]
    allowed=((1<<physical_bits)-1)&~4095
    low_mask=4095 if state['cr4']&(1<<17) else 0x18
    if state['cr3']&~(allowed|low_mask):raise ValueError('Reserved CR3 bits or physical root beyond MAXPHYADDR')
    return bits,shifts,state['cr3']&allowed


def entry_error(value,shift,state,physical_bits,support_1g):
    if value&NX and not state['efer']&(1<<11):return 'NX set while EFER.NXE=0'
    if value&ADDRESS_MASK&~((1<<physical_bits)-1):return 'Physical address bits exceed MAXPHYADDR'
    large=shift in (21,30) and bool(value&128)
    if shift>30 and value&128:return 'PS reserved above PDPT'
    if shift==30 and large and not support_1g:return '1 GiB page unsupported by captured CPUID'
    if large and value&(((1<<shift)-1)&~((1<<13)-1)):
        return 'Misaligned large-page address (PAT bit 12 excluded)'
    return None


def walk(read,address,state,physical_bits,*,access='read',cpl=0,support_1g=True,supervisor_only=False):
    if access not in ('read','write','execute') or cpl not in (0,1,2,3):raise ValueError('Invalid access context')
    bits,shifts,table=geometry(state,physical_bits,supervisor_only=supervisor_only)
    result=dict(virtual_address=address,linear_bits=bits,physical_bits=physical_bits,
        indices=[dict(shift=s,index=(address>>s)&511) for s in shifts],offset_4k=address&4095,
        access=access,cpl=cpl,steps=[],physical_address=None,translation_present=False,access_allowed=False)
    if not canonical(address,bits):return dict(result,status='noncanonical',exception=13,error_code=0)
    user=cpl==3;writable=True;supervisor=False;nx=False
    code=(int(access=='write')<<1)|(int(user)<<2)|(int(access=='execute' and bool(state['efer']&(1<<11)))<<4)
    for shift in shifts:
        index=(address>>shift)&511;entry_address=table+index*8
        try:
            raw=read(entry_address,8)
            if len(raw)!=8:raise CaptureMissing('Truncated physical entry')
        except CaptureMissing as error:
            return dict(result,status='capture_missing',unknown=str(error),missing_entry_address=entry_address)
        value=struct.unpack('<Q',raw)[0]
        step=dict(shift=shift,index=index,table_physical=table,entry_physical=entry_address,
                  entry=value,present=bool(value&1),rw=bool(value&2),user=bool(value&4),
                  nx=bool(value&NX),ps=bool(value&128) if shift!=12 else False,
                  accessed=bool(value&32),dirty=bool(value&64))
        result['steps'].append(step)
        if not value&1:return dict(result,status='not_present',missing_entry=step,exception=14,error_code=code)
        error=entry_error(value,shift,state,physical_bits,support_1g)
        if error:return dict(result,status='reserved_bit',reason=error,exception=14,error_code=code|9)
        writable &= bool(value&2);supervisor |= not bool(value&4);nx |= bool(value&NX)
        if shift==12 or (shift in (21,30) and value&128):
            if supervisor_only and not supervisor:
                raise ValueError('Supervisor-only audit encountered a user translation')
            page_size=1<<shift
            physical=(value&ADDRESS_MASK&~(page_size-1))+(address&(page_size-1))
            result.update(translation_present=True,physical_address=physical,page_size=page_size,
                effective_writable=writable,effective_user=not supervisor,effective_nx=nx,
                global_page=bool(value&256),pat=bool(value&(128 if shift==12 else 4096)))
            denied=(user and supervisor) or (access=='execute' and nx) or (
                access=='write' and not writable and (user or bool(state['cr0']&(1<<16))))
            if denied:return dict(result,status='protection',exception=14,error_code=code|1)
            return dict(result,status='translated',access_allowed=True)
        table=value&ADDRESS_MASK
    raise AssertionError('Paging hierarchy did not reach a leaf')


def walk_range(read,address,size,state,physical_bits,**kwargs):
    if not 0<size<=1<<24 or address+size>1<<64:raise ValueError('Invalid/bounded access span')
    parts=[];cursor=address
    while cursor<address+size:
        item=walk(read,cursor,state,physical_bits,**kwargs)
        count=min(4096-(cursor&4095),address+size-cursor)
        parts.append(dict(bytes=count,walk=item))
        if not item['access_allowed']:return dict(allowed=False,parts=parts)
        cursor+=count
    return dict(allowed=True,parts=parts)


def inventory(read,state,physical_bits,*,support_1g=True,max_entries=1000000):
    bits,shifts,root=geometry(state,physical_bits);leaves=[];visited=set();count=0
    def visit(table,depth,prefix,rw=True,user=True,nx=False):
        nonlocal count
        visited.add(table)
        raw=read(table,4096)
        if len(raw)!=4096:raise CaptureMissing('Truncated physical page table')
        shift=shifts[depth]
        for index,(value,) in enumerate(struct.iter_unpack('<Q',raw)):
            count+=1
            if count>max_entries:raise ValueError('Paging inventory budget exceeded')
            if not value&1:continue
            error=entry_error(value,shift,state,physical_bits,support_1g)
            if error:raise ValueError(f'Invalid paging entry at PA {table+8*index:#x} (shift {shift}, index {index}): {error}')
            linear=prefix|(index<<shift)
            w=rw and bool(value&2);u=user and bool(value&4);x=nx or bool(value&NX)
            if shift==12 or (shift in (21,30) and value&128):
                address=linear|((MASK^((1<<bits)-1)) if linear&(1<<(bits-1)) else 0)
                size=1<<shift
                leaves.append(dict(va=address,end=address+size,pa=value&ADDRESS_MASK&~(size-1),
                    size=size,writable=w,user=u,executable=not x,entry=value))
            else:visit(value&ADDRESS_MASK,depth+1,linear,w,u,x)
    visit(root,0,0)
    leaves.sort(key=lambda x:x['va'])
    if any(a['end']>b['va'] for a,b in zip(leaves,leaves[1:])):raise ValueError('Overlapping virtual mappings')
    return dict(leaves=leaves,table_pages=sorted(visited),entries_examined=count)


def audit_allocations(leaves,expected,ram_ranges,forbidden):
    """Exact expected mapping identity; RAM backing and reservation are separate."""
    pages={}
    for leaf in leaves:
        if leaf['size']!=4096:raise ValueError('This loader contract requires 4 KiB leaves')
        va=leaf['va']
        if va in pages:raise ValueError('Duplicate/overlapping virtual allocation')
        pages[va]=leaf
        pa=leaf['pa']
        if not any(a<=pa and pa+4096<=b for a,b in ram_ranges):raise ValueError('Mapping exposes non-RAM physical bytes')
        if any(pa<b and a<pa+4096 for a,b in forbidden):raise ValueError('Mapping exposes quarantined/reserved physical bytes')
    if set(pages)!=set(expected):raise ValueError('Unexpected or missing loader virtual allocation')
    for va,want in expected.items():
        got=pages[va]
        if (got['pa'],got['writable'],got['executable'],got['user'])!=(want['pa'],want['writable'],want['executable'],False):
            raise ValueError('Physical allocation or effective permissions differ')
    # Physical aliasing is reported, not silently equated to disjoint ownership.
    aliases={}
    for leaf in leaves:aliases.setdefault(leaf['pa'],[]).append(leaf['va'])
    return dict(passed=True,mapped_4k_pages=len(pages),physical_aliases={hex(k):v for k,v in aliases.items() if len(v)>1},
                exact_expected_mapping_set=True,no_unexpected_reserved_exposure=True)


def vm_interior(start,end):
    if not 0<=start<end<=1<<64:raise ValueError('Invalid physical VM interval')
    first=(start+16383)&~16383;last=end&~16383
    return (first,last) if first<last else None


def parse_mpbs(raw,fields):
    """Only recovered fixed offsets; no invented length/version/checksum fields.

    A matching marker is a syntactic fact, never provenance/authentication.
    fields: [{offset,size,consumer_rip,destination?}]. No missing-byte filling.
    """
    marker=raw[4:8] if len(raw)>=8 else None
    result=dict(captured_bytes=len(raw),marker_hex=marker.hex() if marker is not None else None,
        signature_matches=marker==b'MPBS',authenticated=False,self_describing_length_known=False,
        values=[],missing=[])
    for field in fields:
        offset=field['offset'];size=field['size']
        if offset<0 or not 0<size<=4096:raise ValueError('Invalid recovered MPBS field')
        if offset+size>len(raw):result['missing'].append(field);continue
        result['values'].append(dict(**field,bytes_hex=raw[offset:offset+size].hex()))
    result['layout_minimum_bytes']=max([8,*[f['offset']+f['size'] for f in fields]])
    result['syntactically_complete']=result['signature_matches'] and not result['missing']
    return result
