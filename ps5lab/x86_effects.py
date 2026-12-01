"""Finite integer-instruction effect checker for debugger observations.

This is an offline oracle, not the execution backend. QEMU alone executes
the guest. Unsupported ISA, segmented accesses and unknown memory stop before
execution. Reads and expected writes are retained for independent replay.
"""
import re
from functools import lru_cache

MASK=(1<<64)-1
ARITH=0x8d5


class Dependency(ValueError):
    def __init__(self,reason,**detail):
        super().__init__(reason);self.detail=dict(reason=reason,**detail)


@lru_cache(maxsize=128)
def alias(name):
    special={'eax':('rax',32,0),'ax':('rax',16,0),'al':('rax',8,0),'ah':('rax',8,8),
             'ebx':('rbx',32,0),'bx':('rbx',16,0),'bl':('rbx',8,0),'bh':('rbx',8,8),
             'ecx':('rcx',32,0),'cx':('rcx',16,0),'cl':('rcx',8,0),'ch':('rcx',8,8),
             'edx':('rdx',32,0),'dx':('rdx',16,0),'dl':('rdx',8,0),'dh':('rdx',8,8)}
    if name in special:return special[name]
    for root in ('rsi','rdi','rbp','rsp'):
        for short,bits in ((root,64),(root[1:],16),('e'+root[1:],32),(root[1:]+'l',8)):
            if name==short:return root,bits,0
    match=re.fullmatch(r'(r(?:[89]|1[0-5]))([dwb]?)',name)
    if match:return match[1],{'':64,'d':32,'w':16,'b':8}[match[2]],0
    if name in ('rax','rbx','rcx','rdx','rip'):return name,64,0
    if name in ('cs','ss','ds','es','fs','gs'):return name,16,0
    if name in ('cr0','cr2','cr3','cr4','cr8'):return name,64,0
    raise Dependency('unsupported-register',register=name)


def getreg(state,name):
    root,bits,shift=alias(name);return (state[root]>>shift)&((1<<bits)-1)


def putreg(state,name,value):
    root,bits,shift=alias(name);value&=(1<<bits)-1
    if bits in (32,64):state[root]=value
    else:
        mask=((1<<bits)-1)<<shift
        state[root]=(state[root]&~mask)|(value<<shift)


def condition(name,flags):
    cf=bool(flags&1);pf=bool(flags&4);zf=bool(flags&64);sf=bool(flags&128);of=bool(flags&2048)
    tests={'e':zf,'z':zf,'ne':not zf,'nz':not zf,'b':cf,'c':cf,'nae':cf,
           'ae':not cf,'nb':not cf,'nc':not cf,'be':cf or zf,'na':cf or zf,
           'a':not cf and not zf,'nbe':not cf and not zf,'l':sf!=of,'nge':sf!=of,
           'ge':sf==of,'nl':sf==of,'le':zf or sf!=of,'ng':zf or sf!=of,
           'g':not zf and sf==of,'nle':not zf and sf==of,'s':sf,'ns':not sf,
           'o':of,'no':not of,'p':pf,'pe':pf,'np':not pf,'po':not pf}
    if name not in tests:raise Dependency('unsupported-condition',condition=name)
    return tests[name]


def arithmetic(state,kind,a,b,bits):
    mask=(1<<bits)-1;sign=1<<(bits-1);a&=mask;b&=mask
    if kind in ('add','inc','adc'):
        carry=(state['eflags']&1) if kind=='adc' else 0
        full=a+b+carry;v=full&mask;cf=int(full>mask);of=int(bool(~(a^b)&(a^v)&sign));af=((a^b^v)>>4)&1
    elif kind in ('sub','cmp','dec','sbb'):
        carry=(state['eflags']&1) if kind=='sbb' else 0
        v=(a-b-carry)&mask;cf=int(a<b+carry);of=int(bool((a^b)&(a^v)&sign));af=((a^b^v)>>4)&1
    elif kind in ('xor','and','or','test'):
        v={'xor':lambda:a^b,'and':lambda:a&b,'or':lambda:a|b,'test':lambda:a&b}[kind]()&mask
        cf=of=af=0
    else:raise Dependency('unsupported-arithmetic',operation=kind)
    flags=cf|(int((v&255).bit_count()%2==0)<<2)|(af<<4)|(int(v==0)<<6)|(int(bool(v&sign))<<7)|(of<<11)
    if kind in ('inc','dec'):flags=(flags&~1)|(state['eflags']&1)
    state['eflags']=(state['eflags']&~ARITH)|flags
    return v,~0x10 if kind in ('xor','and','or','test') else -1


def validate_rdtsc_context(before,system_state):
    if not (system_state or {}).get('_sony_tmr_hle_continue') or before.get('efer',0)&0x1000:
        raise Dependency('unvalidated-native-tsc-context')
    if before.get('cs',0)&3 and before['cr4']&4:raise Dependency('rdtsc-tsd-privilege')


def predict(insn,before,read,rep_count=None,system_state=None):
    """Return complete predicted register state, reads/writes, defined-flag mask.

    REP can stop between iterations. rep_count is derived from observed RCX
    *after* a debugger step, and is bounded by original RCX and checked against
    RDI, memory stores and RIP. A partial REP is not counted as retired.
    """
    from capstone.x86 import X86_OP_REG,X86_OP_IMM,X86_OP_MEM
    state=dict(before);state['rip']=insn.address+insn.size;reads=[];writes=[];flagmask=-1;system_effects=[]
    def address(op):
        m=op.mem
        segment_base=0
        if m.segment:
            segment=insn.reg_name(m.segment)
            if segment not in ('gs','fs') or not before.get(segment+'_base'):
                raise Dependency('unexplained-segment-base',segment=segment)
            segment_base=before[segment+'_base']
        base=0
        if m.base:base=insn.address+insn.size if insn.reg_name(m.base)=='rip' else getreg(before,insn.reg_name(m.base))
        index=getreg(before,insn.reg_name(m.index)) if m.index else 0
        return (segment_base+((base+index*m.scale+m.disp)&((1<<(insn.addr_size*8))-1)))&MASK
    def load(at,size):
        value=read(at,size);reads.append(dict(address=at,bytes_hex=value.hex()))
        return int.from_bytes(value,'little')
    def value(op):
        if op.type==X86_OP_REG:return getreg(before,insn.reg_name(op.reg))
        if op.type==X86_OP_IMM:return op.imm
        if op.type==X86_OP_MEM:return load(address(op),op.size)
        raise Dependency('unsupported-operand')
    def store(op,v):
        if op.type==X86_OP_REG:putreg(state,insn.reg_name(op.reg),v)
        elif op.type==X86_OP_MEM:writes.append(dict(address=address(op),bytes_hex=(v&((1<<(op.size*8))-1)).to_bytes(op.size,'little').hex()))
        else:raise Dependency('unsupported-destination')
    def push(v):
        state['rsp']=(before['rsp']-8)&MASK
        writes.append(dict(address=state['rsp'],bytes_hex=(v&MASK).to_bytes(8,'little').hex()))
    def segment_load(name,selector):
        if not system_state or 'gdt_base' not in system_state:raise Dependency('unobserved-gdt-contract')
        if selector&4 or (selector&~7)+7>system_state['gdt_limit']:raise Dependency('unsupported-segment-selector',selector=selector)
        at=system_state['gdt_base']+(selector&~7);descriptor=load(at,8)
        if not descriptor&(1<<47) or not descriptor&(1<<44):raise Dependency('invalid-present-segment',selector=selector)
        if name=='cs' and not descriptor&(1<<43):raise Dependency('non-code-far-return-selector')
        if name=='ss' and (descriptor&(1<<43) or not descriptor&(1<<41)):raise Dependency('invalid-stack-selector')
        state[name]=selector&0xffff
        if name in ('fs','gs'):
            state[name+'_base']=((descriptor>>16)&0xffffff)|((descriptor>>32)&0xff000000)
        if not descriptor&(1<<40):
            writes.append(dict(address=at,bytes_hex=(descriptor|(1<<40)).to_bytes(8,'little').hex()))
        system_effects.append(dict(kind='segment',segment=name,selector=selector,descriptor_address=at))
    name=insn.mnemonic.removeprefix('lock ');ops=insn.operands
    if name=='mov' and ops[1].type==X86_OP_REG and insn.reg_name(ops[1].reg) in ('dr0','dr1','dr2','dr3','dr6','dr7'):
        source=insn.reg_name(ops[1].reg)
        bank=(system_state or {}).get('_debug_registers',{})
        if not (system_state or {}).get('_sony_tmr_hle_continue') or source not in bank or 'dr7' not in bank:
            raise Dependency('unmeasured-debug-register',register=source)
        if before.get('cs',0)&3 or bank['dr7']&(1<<13):
            raise Dependency('debug-register-access-exception',register=source)
        store(ops[0],bank[source])
    elif name in ('mov','movabs'):
        destination=insn.reg_name(ops[0].reg) if ops[0].type==X86_OP_REG else None
        if destination=='cr3' and not ((system_state or {}).get('_sony_tmr_hle_continue') and insn.address in (0xffffffff80aa47f7,0xffffffff80aa4844,0xffffffff80bca7dd) and value(ops[1])==before['cr3'] and not before['cr4']&(1<<17) and not before.get('cs',0)&3):
            raise Dependency('new-page-table-root-contract',physical_root=value(ops[1]))
        if destination in ('ds','es','fs','gs','ss'):segment_load(destination,value(ops[1])&0xffff)
        else:store(ops[0],value(ops[1]))
    elif name=='movbe':
        size=ops[0].size
        if size not in (2,4,8) or sum(op.type==X86_OP_MEM for op in ops)!=1:
            raise Dependency('invalid-movbe-operands')
        raw=value(ops[1]).to_bytes(size,'little');store(ops[0],int.from_bytes(raw,'big'))
    elif name in ('movzx','movsx','movsxd'):
        v=value(ops[1]);bits=ops[1].size*8
        if name!='movzx' and v&(1<<(bits-1)):v-=1<<bits
        store(ops[0],v)
    elif name=='lea':store(ops[0],address(ops[1]))
    elif name=='pushfq':push(before['eflags']&~((1<<16)|(1<<17)))
    elif name=='push':push(value(ops[0]))
    elif name=='pop':store(ops[0],load(before['rsp'],8));state['rsp']=before['rsp']+8
    elif name in ('popfq','popf'):state['eflags']=load(before['rsp'],8);state['rsp']=before['rsp']+8
    elif name=='call':state['rip']=value(ops[0])&MASK;push(insn.address+insn.size)
    elif name=='ret':state['rip']=load(before['rsp'],8);state['rsp']=before['rsp']+8
    elif name=='retfq':
        target=load(before['rsp'],8);selector=load(before['rsp']+8,8)&0xffff
        if selector&3!=before['cs']&3:raise Dependency('unsupported-privilege-changing-far-return')
        segment_load('cs',selector);state['rip']=target;state['rsp']=before['rsp']+16
    elif name=='jmp':state['rip']=value(ops[0])&MASK
    elif name=='cmpxchg':
        bits=ops[0].size*8;old=value(ops[0]);source=value(ops[1]);acc='rax' if bits==64 else 'eax'
        accumulator=getreg(before,acc);_,flagmask=arithmetic(state,'cmp',accumulator,old,bits)
        if accumulator==old:store(ops[0],source)
        else:
            putreg(state,acc,old)
            if ops[0].type==X86_OP_MEM:store(ops[0],old)
    elif name=='xchg':
        if any(op.type!=X86_OP_REG for op in ops):raise Dependency('unadmitted-memory-xchg')
        left=value(ops[0]);right=value(ops[1]);store(ops[0],right);store(ops[1],left)
    elif name=='xadd':
        old=value(ops[0]);source=value(ops[1]);result,flagmask=arithmetic(state,'add',old,source,ops[0].size*8)
        store(ops[0],result);store(ops[1],old)
    elif name.startswith('j'):
        if condition(name[1:],before['eflags']):state['rip']=value(ops[0])&MASK
    elif name in ('cmp','test','add','sub','adc','sbb','xor','and','or','inc','dec'):
        a=value(ops[0]);b=1 if name in ('inc','dec') else value(ops[1]);bits=ops[0].size*8
        v,flagmask=arithmetic(state,name,a,b,bits)
        if name not in ('cmp','test'):store(ops[0],v)
    elif name in ('shlx','shrx','sarx'):
        bits=ops[0].size*8
        if bits not in (32,64):raise Dependency('unsupported-bmi2-shift-width',bits=bits)
        source=value(ops[1]);count=value(ops[2])&(bits-1)
        if name=='sarx' and source&(1<<(bits-1)):source-=1<<bits
        store(ops[0],((source<<count) if name=='shlx' else (source>>count))&((1<<bits)-1))
        # BMI2 three-operand shifts preserve every flag, including count zero.
    elif name in ('shl','shr','sar'):
        a=value(ops[0]);bits=ops[0].size*8;count=value(ops[1])&(63 if bits==64 else 31)
        if count:
            if count>bits:raise Dependency('undefined-shift-carry')
            shifted=a-(1<<bits) if name=='sar' and a&(1<<(bits-1)) else a
            v=((a<<count) if name=='shl' else (shifted>>count))&((1<<bits)-1)
            cf=((a>>(bits-count)) if name=='shl' else (a>>(count-1)))&1
            of=((v>>(bits-1))^cf)&1 if name=='shl' else (0 if name=='sar' else (a>>(bits-1))&1)
            flags=cf|(int((v&255).bit_count()%2==0)<<2)|(int(v==0)<<6)|(((v>>(bits-1))&1)<<7)|(of<<11)
            state['eflags']=(before['eflags']&~ARITH)|flags
            flagmask=~(0x10|(0x800 if count!=1 else 0));store(ops[0],v)
    elif name.startswith('set'):store(ops[0],int(condition(name[3:],before['eflags'])))
    elif name.startswith('cmov'):
        v=value(ops[1])  # Memory operand can fault even if condition is false.
        if condition(name[4:],before['eflags']):store(ops[0],v)
    elif name=='cdqe':
        v=before['rax']&0xffffffff;state['rax']=v if v<1<<31 else (v-(1<<32))&MASK
    elif name in ('cdq','cqo'):
        bits=32 if name=='cdq' else 64
        putreg(state,'edx' if bits==32 else 'rdx',((1<<bits)-1) if before['rax']&(1<<(bits-1)) else 0)
    elif name in ('neg','not'):
        v=value(ops[0]);bits=ops[0].size*8
        if name=='neg':v,flagmask=arithmetic(state,'sub',0,v,bits)
        else:v=~v
        store(ops[0],v)
    elif name=='imul':
        bits=ops[0].size*8
        if len(ops) not in (1,2,3) or bits not in (8,16,32,64) or bits==8 and len(ops)!=1:
            raise Dependency('unsupported-imul-form')
        mask=(1<<bits)-1;sign=1<<(bits-1)
        def signed(v):
            v&=mask;return v-(1<<bits) if v&sign else v
        if len(ops)==1:
            left=signed(before['rax']);right=signed(value(ops[0]))
        else:
            left=signed(value(ops[0] if len(ops)==2 else ops[1]));right=signed(value(ops[1] if len(ops)==2 else ops[2]))
        product=left*right;overflow=not -sign<=product<sign
        if len(ops)==1:
            if bits==8:putreg(state,'ax',product)
            else:
                putreg(state,{16:'ax',32:'eax',64:'rax'}[bits],product)
                putreg(state,{16:'dx',32:'edx',64:'rdx'}[bits],product>>bits)
        else:store(ops[0],product)
        state['eflags']=(before['eflags']&~0x801)|(0x801 if overflow else 0)
        flagmask=~0xd4  # SF/ZF/AF/PF undefined; CF/OF indicate signed truncation.
    elif name in ('div','idiv'):
        bits=ops[0].size*8
        if bits not in (16,32,64):raise Dependency('unsupported-division-width')
        mask=(1<<bits)-1;divisor=value(ops[0])&mask;dividend=((before['rdx']&mask)<<bits)|(before['rax']&mask)
        if name=='idiv':
            if divisor&(1<<(bits-1)):divisor-=1<<bits
            if dividend&(1<<(2*bits-1)):dividend-=1<<(2*bits)
        if not divisor:raise Dependency('division-by-zero')
        quotient=abs(dividend)//abs(divisor)
        if (dividend<0)!=(divisor<0):quotient=-quotient
        remainder=dividend-quotient*divisor
        low,high=(-(1<<(bits-1)),1<<(bits-1)) if name=='idiv' else (0,1<<bits)
        if not low<=quotient<high:raise Dependency('division-overflow')
        putreg(state,{16:'ax',32:'eax',64:'rax'}[bits],quotient)
        putreg(state,{16:'dx',32:'edx',64:'rdx'}[bits],remainder)
        flagmask=~ARITH
    elif name in ('bt','btr','bts','btc'):
        if ops[0].type!=X86_OP_REG:raise Dependency('unsupported-memory-bit-string')
        bit=value(ops[1])%(ops[0].size*8)
        original=value(ops[0])
        state['eflags']=(before['eflags']&~1)|((original>>bit)&1)
        if name=='btr':store(ops[0],original&~(1<<bit))
        elif name=='bts':store(ops[0],original|(1<<bit))
        elif name=='btc':store(ops[0],original^(1<<bit))
        flagmask=~0x894  # ZF unaffected; OF/SF/AF/PF undefined.
    elif name in ('ror','rol'):
        bits=ops[0].size*8
        if bits not in (16,32,64):raise Dependency('unsupported-rotate-width',bits=bits)
        count=value(ops[1])&(63 if bits==64 else 31);v=value(ops[0])&((1<<bits)-1)
        if count>=bits:raise Dependency('unadmitted-full-width-rotate',bits=bits,count=count)
        if count:
            result=((v>>count)|(v<<(bits-count))) if name=='ror' else ((v<<count)|(v>>(bits-count)))
            result&=(1<<bits)-1
        else:result=v
        store(ops[0],result)
        if count:
            cf=((result>>(bits-1))&1) if name=='ror' else (result&1)
            state['eflags']=(before['eflags']&~1)|cf
            if count==1:
                of=(((result>>(bits-1))^(result>>(bits-2)))&1) if name=='ror' else (((result>>(bits-1))^cf)&1)
                state['eflags']=(state['eflags']&~0x800)|(of<<11)
            else:flagmask=~0x800
    elif name=='rorx':
        bits=ops[0].size*8
        if bits not in (32,64):raise Dependency('unsupported-rorx-width',bits=bits)
        count=value(ops[2])&(bits-1);v=value(ops[1])&((1<<bits)-1)
        store(ops[0],((v>>count)|(v<<(bits-count)))&((1<<bits)-1) if count else v)
    elif name=='andn':
        bits=ops[0].size*8
        if bits not in (32,64):raise Dependency('unsupported-andn-width',bits=bits)
        result=(~value(ops[1])&value(ops[2]))&((1<<bits)-1);store(ops[0],result)
        state['eflags']=(before['eflags']&~ARITH)|(int(result==0)<<6)|(((result>>(bits-1))&1)<<7)
        flagmask=~0x14  # AF and PF undefined; CF/OF clear, SF/ZF reflect result.
    elif name=='pdep':
        bits=ops[0].size*8
        if (len(ops)!=3 or ops[0].type!=X86_OP_REG or bits not in (32,64)
                or any(op.size!=ops[0].size for op in ops)):raise Dependency('unsupported-pdep-operands')
        source=value(ops[1]);mask=value(ops[2])&((1<<bits)-1);result=0
        while mask:
            bit=mask&-mask
            if source&1:result|=bit
            source>>=1;mask^=bit
        store(ops[0],result)
    elif name=='bsf':
        if (len(ops)!=2 or ops[0].type!=X86_OP_REG or ops[0].size not in (2,4,8)
                or ops[1].size!=ops[0].size):raise Dependency('unsupported-bsf-operands')
        source=value(ops[1])&((1<<(ops[0].size*8))-1)
        if not source:raise Dependency('undefined-bsf-zero-destination')
        store(ops[0],(source&-source).bit_length()-1)
        state['eflags']=before['eflags']&~0x40
        flagmask=~(ARITH&~0x40)
    elif name=='popcnt':
        if (len(ops)!=2 or ops[0].type!=X86_OP_REG or ops[0].size not in (2,4,8)
                or ops[1].size!=ops[0].size):raise Dependency('unsupported-popcnt-operands')
        source=value(ops[1])&((1<<(ops[0].size*8))-1)
        store(ops[0],source.bit_count())
        state['eflags']=(before['eflags']&~ARITH)|(0x40 if source==0 else 0)
    elif name=='blsr':
        bits=ops[0].size*8
        if (len(ops)!=2 or bits not in (32,64) or ops[0].type!=X86_OP_REG
                or ops[1].type not in (X86_OP_REG,X86_OP_MEM) or ops[1].size!=ops[0].size):
            raise Dependency('unsupported-blsr-operands')
        source=value(ops[1]);result=source&(source-1);store(ops[0],result)
        state['eflags']=(before['eflags']&~ARITH)|int(source==0)|(int(result==0)<<6)|(((result>>(bits-1))&1)<<7)
        flagmask=~0x14  # Intel SDM BLSR: only AF/PF undefined; OF clear.
    elif name=='bextr':
        bits=ops[0].size*8;source=value(ops[1]);control=value(ops[2]);start=control&255;length=(control>>8)&255
        result=0 if start>=bits else (source>>start)&((1<<min(length,bits-start))-1)
        store(ops[0],result)
        state['eflags']=(before['eflags']&~ARITH)|(int(result==0)<<6)
        flagmask=~0x94  # AF, SF, PF are undefined; CF and OF clear, ZF reflects result.
    elif name=='ltr':
        selector=value(ops[0])&0xffff
        context=system_state or {}
        if before.get('cs',0)&3 or selector&4 or selector&~7==0:
            raise Dependency('invalid-task-register-load',selector=selector)
        if 'gdt_base' not in context or (selector&~7)+15>context['gdt_limit']:
            raise Dependency('unmodeled-task-descriptor',selector=selector)
        at=context['gdt_base']+(selector&~7);raw=load(at,16)
        low=raw&((1<<64)-1);high=raw>>64
        if (low>>40)&0x9f!=0x89 or high>>32:
            raise Dependency('unsupported-task-descriptor',descriptor=hex(raw))
        base=((low>>16)&0xffffff)|((low>>32)&0xff000000)|((high&0xffffffff)<<32)
        if not (base<1<<47 or base>=((1<<64)-(1<<47))):
            raise Dependency('noncanonical-task-base',base=base)
        limit=(low&0xffff)|((low>>32)&0xf0000)
        if low&(1<<55):limit=(limit<<12)|4095
        writes.append(dict(address=at,bytes_hex=(low|(1<<41)).to_bytes(8,'little').hex()))
        system_effects.append(dict(kind='tr',selector=selector,base=base,limit=limit))
    elif name in ('sgdt','sidt','sldt','str'):
        if before.get('cs',0)&3 and before['cr4']&(1<<11):raise Dependency('umip-descriptor-store')
        bank=(system_state or {}).get('_descriptor_registers',{})
        if name in ('sgdt','sidt'):
            key='gdt' if name=='sgdt' else 'idt'
            if key+'_base' not in bank or key+'_limit' not in bank:raise Dependency('unmeasured-descriptor-register',register=key)
            raw=bank[key+'_limit'].to_bytes(2,'little')+bank[key+'_base'].to_bytes(8,'little')
            writes.append(dict(address=address(ops[0]),bytes_hex=raw.hex()))
        else:
            key='ldt' if name=='sldt' else 'tr'
            if key not in bank:raise Dependency('unmeasured-descriptor-register',register=key)
            store(ops[0],bank[key])
    elif name in ('lgdt','lidt'):
        at=address(ops[0]);descriptor=load(at,10).to_bytes(10,'little')
        system_effects.append(dict(kind='gdt' if name=='lgdt' else 'idt',
            base=int.from_bytes(descriptor[2:],'little'),limit=int.from_bytes(descriptor[:2],'little')))
    elif name in ('rdmsr','wrmsr'):
        msr=before['rcx']&0xffffffff
        fields={0xc0000100:'fs_base',0xc0000101:'gs_base',0xc0000102:'k_gs_base',0xc0000080:'efer'}
        legacy=(system_state or {}).get('_legacy_lbr',{})
        if ((system_state or {}).get('_sony_msr_experiment') is True and
                msr in range(0xc000010f,0xc0000118)):
            # Explicit synthetic oracle only. No exception/LBR side effects,
            # and no mutation while predicting or independently verifying.
            if before.get('cs',0)&3:
                raise Dependency('privileged-msr-access',msr=msr)
            shadow=system_state['_sony_shadow']
            if name=='rdmsr':
                putreg(state,'eax',shadow[msr]);putreg(state,'edx',shadow[msr]>>32)
            else:
                value=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
                if msr==0xc000010f and value!=1:
                    raise Dependency('unsupported-synthetic-control-value',msr=msr,value=value)
                system_effects.append(dict(kind='synthetic-sony-msr',msr=msr,value=value))
        elif msr==0xc0000103 and name=='wrmsr' and (system_state or {}).get('_native_xstate_receipts'):
            value=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
            if before.get('cs',0)&3 or value>0xffffffff:raise Dependency('invalid-tsc-aux-write',value=value)
            system_effects.append(dict(kind='tsc-aux',value=value))
        elif msr==0x1d9 and (system_state or {}).get('_sony_tmr_hle_continue'):
            if before.get('cs',0)&3:raise Dependency('privileged-msr-access',msr=msr)
            if name=='wrmsr':
                value=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
                if value&~0x3d:raise Dependency('unsupported-amd-debugctl-control',msr=msr,value=value)
                system_effects.append(dict(kind='architectural-msr',msr=msr,value=value))
            else:
                bank=system_state.get('_architectural_msr',{})
                if msr not in bank:raise Dependency('unmeasured-debugctl',msr=msr)
                putreg(state,'eax',bank[msr]);putreg(state,'edx',bank[msr]>>32)
        elif msr==0x277 and name=='wrmsr' and (system_state or {}).get('_sony_tmr_hle_continue') and insn.address==0xffffffff80aa47ff:
            if before.get('cs',0)&3:raise Dependency('privileged-msr-access',msr=msr)
            pat=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
            if any((pat>>(8*n))&255 not in (0,1,4,5,6,7) for n in range(8)):
                raise Dependency('invalid-pat-memory-type',value=pat)
            system_effects.append(dict(kind='native-pat-write',msr=msr,value=pat,internal_readback_verified=False))
        elif msr in (0xc0000081,0xc0000082,0xc0000083,0xc0000084,0x174,0x175,0x176):
            # Documented syscall/sysenter state. Read values only after a
            # measured initialization; no assumed architectural reset value.
            if before.get('cs',0)&3:raise Dependency('privileged-msr-access',msr=msr)
            if name=='rdmsr':
                bank=(system_state or {}).get('_architectural_msr',{})
                if msr not in bank:raise Dependency('unmeasured-architectural-msr',msr=msr)
                putreg(state,'eax',bank[msr]);putreg(state,'edx',bank[msr]>>32)
            else:
                value=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
                if msr==0x174:value&=0xffff
                system_effects.append(dict(kind='architectural-msr',msr=msr,value=value))
        elif name=='rdmsr' and msr in (0x1d9,0x1db,0x1dc,0x1dd,0x1de) and msr in legacy:
            # Measured observer input only: reset-qualified early probes or
            # fresh pre-RDMSR QMP measurements. This does not emulate evolving LBR.
            putreg(state,'eax',legacy[msr]);putreg(state,'edx',legacy[msr]>>32)
        elif msr not in fields:raise Dependency('unmodeled-msr-contract',msr=msr,mnemonic=name)
        elif name=='rdmsr':putreg(state,'eax',before[fields[msr]]);putreg(state,'edx',before[fields[msr]]>>32)
        else:
            key=fields[msr]
            v=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
            if key=='efer':v=(v&~0x400)|(before['efer']&0x400)
            state[key]=v
    elif name=='clts':
        if not (system_state or {}).get('_native_xstate_receipts') or before.get('cs',0)&3:
            raise Dependency('unvalidated-clts-context')
        state['cr0']&=~8
    elif name in ('fninit','fldcw','ldmxcsr'):
        if not (system_state or {}).get('_native_xstate_receipts') or before['cr0']&12:
            raise Dependency('unvalidated-fpu-init-context')
        if name=='fninit':updates=dict(fcw=0x37f,fsw=0,top=0,fop=0,fip=0,fdp=0,fcs=0,fds=0,tags=[1]*8)
        elif name=='fldcw':updates=dict(fcw=value(ops[0]))
        else:
            leaf=system_state['_cpuid'][(1,0)]
            v=value(ops[0])
            if not before['cr4']&0x200 or not leaf[3]&(1<<25) or v&~0xffff:
                raise Dependency('unsupported-mxcsr-context-or-value',value=v)
            updates=dict(mxcsr=v)
        system_effects.append(dict(kind='fpu-control',updates=updates))
    elif name=='xsetbv':
        if not (system_state or {}).get('_native_xstate_receipts') or before.get('cs',0)&3 or not before['cr4']&(1<<18):
            raise Dependency('unvalidated-xsetbv-context')
        profile=system_state.get('_cpuid',{});leaf=profile.get((1,0));xsave=profile.get((13,0))
        mask=((before['rdx']&0xffffffff)<<32)|(before['rax']&0xffffffff)
        if not leaf or not leaf[2]&(1<<26) or not xsave:raise Dependency('unmeasured-xsave-support')
        supported=xsave[0]|(xsave[3]<<32)
        if before['rcx']&0xffffffff or mask not in (1,3,7) or mask&~supported:
            raise Dependency('unsupported-xcr0-mask',value=mask,supported=supported)
        system_effects.append(dict(kind='xcr0',value=mask))
    elif name=='rdtsc':
        validate_rdtsc_context(before,system_state)
        sample=(system_state or {}).get('_native_tsc_sample')
        if not sample or sample.get('rip')!=insn.address or type(sample.get('value')) is not int or not 0<=sample['value']<=MASK:
            raise Dependency('unmeasured-native-tsc')
        putreg(state,'eax',sample['value']&0xffffffff);putreg(state,'edx',sample['value']>>32)
    elif name=='cpuid':
        key=(before['rax']&0xffffffff,before['rcx']&0xffffffff)
        xstate_context=bool(system_state and system_state.get('_native_xstate_receipts') and '_xcr0' in system_state and key==(13,0))
        if not system_state or '_cpuid' not in system_state or ((before['cr4']^system_state['_cpuid_cr4'])&(1<<18) and key[0]!=1 and not xstate_context):
            raise Dependency('unmeasured-cpuid-context',leaf=key[0],subleaf=key[1])
        if key not in system_state['_cpuid'] and key[0] in system_state.get('_cpuid_ignore_subleaf',()):key=(key[0],0)
        if key not in system_state['_cpuid']:raise Dependency('unmeasured-cpuid-input',leaf=key[0],subleaf=key[1])
        values=list(system_state['_cpuid'][key])
        if xstate_context:
            size=576
            for bit in range(2,64):
                if system_state['_xcr0']&(1<<bit):
                    row=system_state['_cpuid'].get((13,bit))
                    if not row or not row[0]:raise Dependency('unmeasured-xstate-component',component=bit)
                    size=max(size,row[1]+row[0])
            values[1]=size
        if key[0]==1 and values[2]&(1<<26):values[2]=(values[2]&~(1<<27))|((int(bool(before['cr4']&(1<<18))))<<27)
        for register,v in zip(('eax','ebx','ecx','edx'),values):putreg(state,register,v)
    elif name=='cli':
        if before.get('cs',0)&3 or before['eflags']&(1<<17):raise Dependency('unsupported-cli-privilege-context')
        state['eflags']&=~0x200
    elif name=='std':state['eflags']|=0x400
    elif name=='cld':state['eflags']&=~0x400
    elif name in ('nop','movsxd','mfence'):pass
    elif name=='invlpg':
        if before.get('cs',0)&3:raise Dependency('privileged-invlpg')
        target=address(ops[0])
        if not (target<1<<47 or target>=((1<<64)-(1<<47))):raise Dependency('unadmitted-invlpg-address',address=target)
        system_effects.append(dict(kind='native-invlpg',address=target,internal_tlb_readback_verified=False))
    elif name=='wbinvd':
        if before['cs']&3:raise Dependency('privileged-cache-operation',mnemonic=name)
        # QEMU executes the cache operation. This oracle checks architectural
        # registers only; it does not claim to verify physical cache contents.
    elif name in ('rep stosq','rep stosb','rep movsq','rep movsb'):
        size=8 if name.endswith(('stosq','movsq')) else 1
        count=before['rcx'] if rep_count is None else rep_count
        direction=-1 if before['eflags']&0x400 else 1
        if not 0<=count<=before['rcx'] or before['rcx']*size>65536:
            raise Dependency('unsupported-repeat-range')
        if count:
            destination=before['rdi']-(count-1)*size if direction<0 else before['rdi']
            if 'movs' in name:
                source=before['rsi']-(count-1)*size if direction<0 else before['rsi']
                overlap=destination<source+count*size and source<destination+count*size
                if overlap and ((direction>0 and destination>source) or (direction<0 and destination<source)):
                    raise Dependency('overlapping-repeat-copy')
                payload=load(source,count*size).to_bytes(count*size,'little')
            else:
                pattern=(before['rax']&((1<<(size*8))-1)).to_bytes(size,'little');payload=pattern*count
            writes.append(dict(address=destination,bytes_hex=payload.hex()))
        if 'movs' in name:state['rsi']=(before['rsi']+direction*count*size)&MASK
        state['rdi']=(before['rdi']+direction*count*size)&MASK;state['rcx']=before['rcx']-count
        if state['rcx']:
            state['rip']=insn.address;state['eflags']|=0x10000
        else:state['eflags']&=~0x10000
    else:raise Dependency('unsupported-original-instruction',mnemonic=name,operands=insn.op_str)
    result=dict(after=state,reads=reads,writes=writes,flags_mask=flagmask)
    if system_effects:result['system_effects']=system_effects
    return result


def verify(insn,before,after,read,writes_after,system_state=None):
    count=None
    if insn.mnemonic.startswith('rep '):
        count=before['rcx']-after['rcx']
        if before['rcx'] and count<1:raise ValueError('REP made no architectural progress')
    expected=predict(insn,before,read,rep_count=count,system_state=system_state)
    # QEMU can report the final REP iteration before moving RIP off the opcode.
    if insn.mnemonic.startswith('rep ') and before['rcx'] and expected['after']['rcx']==0 and after['rip']==insn.address:
        expected['after']['rip']=insn.address
        expected['after']['eflags']|=0x10000
    for key,v in expected['after'].items():
        mask=expected['flags_mask'] if key=='eflags' else -1
        if after[key]&mask!=v&mask:raise ValueError(f'{insn.address:x}: unexpected register {key}')
    if writes_after!=expected['writes']:raise ValueError('Observed memory writes differ')
    return expected
