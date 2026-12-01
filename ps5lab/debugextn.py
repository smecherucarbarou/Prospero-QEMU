"""Evidence-based classification; no undocumented Sony MSR semantics assumed."""
import struct

MSR=0xc000010f
CASES=[(0,MSR,0),*[(1,MSR,v) for v in (0,1,2,3,4,0x18,0x40,(1<<64)-1)],
       (0,MSR,0),(0,0xc0000110,0),(0,0xc0000080,0)]
HANDLER_CASES=[(0,index,0) for index in (0x1dd,0x1de,*range(0xc0000110,0xc0000118),0x1d9,0xc0000080)]
LEGACY_LBR_CASES=[(op,index,value) for index in (0x1d9,0x1db,0x1dc,0x1dd,0x1de)
                  for op,value in ((0,0),(1,0),(1,1))]+[(0,0xc0000080,0)]


def cpuid_contract(profile):
    rows={(r['leaf'],r['subleaf']):r for r in profile['rows']}
    if len(rows)!=len(profile['rows']):raise ValueError('Ambiguous CPUID records')
    def row(leaf):
        if (leaf,0) not in rows:raise ValueError('Required CPUID measurement absent')
        return rows[(leaf,0)]
    base=row(0);extended=row(0x80000000);signature=row(1)['eax']
    vendor=b''.join(base[k].to_bytes(4,'little') for k in ('ebx','edx','ecx')).decode('ascii')
    family=(signature>>8)&15;model=(signature>>4)&15
    if family==15:family+=(signature>>20)&255
    if ((signature>>8)&15) in (6,15):model|=((signature>>16)&15)<<4
    # Returned bits for an out-of-range input are real observations but cannot
    # be interpreted as the unsupported feature leaf's architectural fields.
    lbr=bool(row(0x80000022)['eax']&2) if extended['eax']>=0x80000022 else False
    return dict(vendor=vendor,family=family,model=model,stepping=signature&15,
        max_basic=base['eax'],max_extended=extended['eax'],architectural_lbr_stack=lbr,
        raw_out_of_range_80000022=rows.get((0x80000022,0)),
        debugextn_value_one_has_public_semantics=False,
        documented_architectural_enable_bit=6,documented_architectural_reserved_mask=((1<<64)-1)^0x40,
        limited_to_documented_lbr_layout=True,sony_specific_bit_zero_semantics='unknown')


def decode_mailbox(raw,cases=CASES):
    if len(raw)!=16+64*len(cases) or raw[:8]!=b'DBGEXT01':raise ValueError('Invalid debug-extension mailbox')
    count,status=struct.unpack_from('<II',raw,8)
    if count!=len(cases) or status!=1:raise ValueError('Incomplete debug-extension probe')
    rows=[]
    for index in range(count):
        op,msr,requested,result,gp,error,rip,flags=struct.unpack_from('<IIQQIIQQ',raw,16+index*64)
        rows.append(dict(operation=op,msr=msr,requested=requested,result=result,
                         gp_count=gp,error_code=error,fault_rip=rip,saved_flags=flags))
    return rows


def validate_mailbox(rows,strict,read_rip,write_rip,cases=CASES):
    if len(rows)!=len(cases):raise ValueError('Missing MSR test rows')
    for row,expected in zip(rows,cases):
        if (row['operation'],row['msr'],row['requested'])!=expected:raise ValueError('MSR test identity changed')
        fault=strict and row['msr']!=0xc0000080
        if row['gp_count']!=int(fault) or row['error_code']!=0:raise ValueError('Unexpected MSR exception')
        if row['fault_rip']!=((write_rip if row['operation'] else read_rip) if fault else 0):raise ValueError('Wrong MSR fault origin')
        result=row['requested'] if row['operation'] or fault else (0xd00 if row['msr']==0xc0000080 else 0)
        if row['result']!=result:raise ValueError('MSR result/state differs')
    return True


def interrupt_gate(raw,vector,limit):
    if not 0<=vector<256 or vector*16+15>limit or len(raw)!=16:raise ValueError('Invalid IDT extent')
    lo,selector,ist,attributes,mid,hi,reserved=struct.unpack('<HHBBHII',raw)
    target=lo|(mid<<16)|(hi<<32)
    if reserved or ist or attributes!=0x8e or selector!=0x20:raise ValueError('Unsupported native exception gate')
    if target<0xffff800000000000:raise ValueError('Non-kernel exception target')
    return dict(vector=vector,selector=selector,target=target,ist=ist,attributes=attributes,raw_hex=raw.hex())


def validate_gp_frame(before,after,frame,gate):
    if len(frame)!=48:raise ValueError('Invalid long-mode #GP frame')
    error,rip,cs,flags,rsp,ss=struct.unpack('<6Q',frame)
    if (error,rip,cs,rsp,ss)!=(0,before['rip'],before['cs'],before['rsp'],before['ss']):raise ValueError('Wrong #GP origin/frame')
    # Fault-class exception saves RF=1; no other flags are invented.
    if flags!=before['eflags']|0x10000:raise ValueError('Unexpected saved #GP flags')
    if after['rip']!=gate['target'] or after['rsp']!=(before['rsp']&~15)-48:raise ValueError('Wrong native #GP entry')
    for name,value in before.items():
        if name not in ('rip','rsp','eflags') and after[name]!=value:raise ValueError('Unexpected fault-side register: '+name)
    if after['eflags']!=before['eflags']&~(0x10000|0x100|0x200|0x4000|0x20000):raise ValueError('Unexpected handler flags')
    return dict(error_code=error,fault_rip=rip,saved_cs=cs,saved_flags=flags,saved_rsp=rsp,saved_ss=ss,
                exception_vector=13,instruction_retired=False,handler_instructions_executed=0)
