"""Read-only, bounded instruction oracle for the original flag-16 predicate.

Only the small integer/branch subset reached with EDI=16 is supported. Stack
frame push/pop are balanced bookkeeping; no callback, guest or MSR is run.
This is host simulation, never a count of retired Sony instructions.
"""
MASK=(1<<64)-1


def evaluate(read,entry,address,size,*,budget=160):
    if any(type(v) is not int or not 0<=v<=MASK for v in (entry,address,size)) or type(budget) is not int or not 1<=budget<=1000:
        raise ValueError('Invalid oracle coordinates/budget')
    from capstone import Cs,CS_ARCH_X86,CS_MODE_64
    from capstone.x86 import X86_OP_REG,X86_OP_MEM,X86_OP_IMM
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
    regs={'rdi':16,'rsi':address,'rdx':size,'rsp':0x1000,'rbp':0};rip=entry
    zf=cf=False;trace=[];depth=0
    aliases={'eax':('rax',32),'ecx':('rcx',32),'edx':('rdx',32),
             'edi':('rdi',32),'esi':('rsi',32),'dil':('rdi',8)}
    def get(name):
        base,width=aliases.get(name,(name,64))
        if base not in regs:raise ValueError('Oracle read of undefined register '+base)
        return regs[base]&((1<<width)-1)
    def put(name,value):
        base,width=aliases.get(name,(name,64))
        if width==8:raise ValueError('Unsupported partial register destination')
        regs[base]=value&((1<<width)-1)
    for _ in range(budget):
        ins=next(md.disasm(read(rip,15),rip,count=1),None)
        if ins is None:raise ValueError('Undecodable predicate instruction')
        trace.append(rip);next_=rip+ins.size;ops=ins.operands
        def effective(op):
            m=op.mem
            if m.segment:raise ValueError('Unexpected segmented oracle operand')
            base=next_ if ins.reg_name(m.base)=='rip' else get(ins.reg_name(m.base)) if m.base else 0
            index=get(ins.reg_name(m.index))*m.scale if m.index else 0
            return (base+index+m.disp)&MASK
        def value(op):
            if op.type==X86_OP_REG:return get(ins.reg_name(op.reg))
            if op.type==X86_OP_IMM:return op.imm&MASK
            if op.type==X86_OP_MEM:
                raw=read(effective(op),op.size)
                if len(raw)!=op.size:raise ValueError('Short predicate data read')
                return int.from_bytes(raw,'little')
            raise ValueError('Unsupported predicate operand')
        def destination(op,v):
            if op.type!=X86_OP_REG:raise ValueError('Oracle forbids data writes')
            put(ins.reg_name(op.reg),v)
        name=ins.mnemonic
        if name=='push':
            if ins.op_str!='rbp':raise ValueError('Unexpected stack push')
            depth+=1
        elif name=='pop':
            if ins.op_str!='rbp' or depth!=1:raise ValueError('Unbalanced stack pop')
            depth-=1
        elif name=='mov':destination(ops[0],value(ops[1]))
        elif name=='movsxd':
            v=value(ops[1]);bits=ops[1].size*8
            destination(ops[0],v-(1<<bits) if v&(1<<(bits-1)) else v)
        elif name=='lea':destination(ops[0],effective(ops[1]))
        elif name=='dec':
            v=(value(ops[0])-1)&((1<<(ops[0].size*8))-1);destination(ops[0],v);zf=v==0
        elif name=='add':destination(ops[0],value(ops[0])+value(ops[1]))
        elif name in ('cmp','test'):
            a,b=value(ops[0]),value(ops[1]);zf=(a==b) if name=='cmp' else (a&b)==0
            cf=a<b if name=='cmp' else False
        elif name=='xor':
            same=ops[0].type==ops[1].type==X86_OP_REG and ops[0].reg==ops[1].reg
            v=0 if same else value(ops[0])^value(ops[1]);destination(ops[0],v);zf=v==0;cf=False
        elif name in ('je','jz','jne','jnz','ja','jb','jbe','jmp'):
            taken={'je':zf,'jz':zf,'jne':not zf,'jnz':not zf,'ja':not cf and not zf,
                   'jb':cf,'jbe':cf or zf,'jmp':True}[name]
            if taken:next_=value(ops[0])
        elif name=='ret':
            if depth:raise ValueError('Unbalanced predicate return')
            return dict(value=get('eax'),simulated_steps=len(trace),rips=trace,native_execution=False)
        else:raise ValueError('Unsupported oracle instruction '+name)
        rip=next_&MASK
    raise ValueError('Predicate oracle instruction budget exceeded')
