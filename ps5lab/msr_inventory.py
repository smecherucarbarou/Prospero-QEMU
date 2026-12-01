"""Conservative static MSR data flow for stripped x86-64 code.

This is an inventory, not a hardware model or a proof of executable-code
coverage. Unknown inputs, indirect transfers and decoder ambiguities remain
explicit. In particular, writable ELF bytes are never read as constants.
"""
from bisect import bisect_right
from collections import deque
from dataclasses import dataclass
from itertools import product

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

MASK = (1 << 64) - 1
REGS = ('rax', 'rbx', 'rcx', 'rdx', 'rsi', 'rdi', 'rbp', 'rsp',
        *(f'r{i}' for i in range(8, 16)))
VOLATILE = ('rax', 'rcx', 'rdx', 'rsi', 'rdi', *(f'r{i}' for i in range(8, 12)))
ALIASES = {}
for names in (('rax','eax','ax','al','ah'), ('rbx','ebx','bx','bl','bh'),
              ('rcx','ecx','cx','cl','ch'), ('rdx','edx','dx','dl','dh'),
              ('rsi','esi','si','sil'), ('rdi','edi','di','dil'),
              ('rbp','ebp','bp','bpl'), ('rsp','esp','sp','spl')):
    for name in names:
        ALIASES[name] = names[0]
for n in range(8, 16):
    for suffix in ('', 'd', 'w', 'b'):
        ALIASES[f'r{n}{suffix}'] = f'r{n}'


@dataclass(frozen=True)
class Value:
    # None means an unbounded set. A finite set is a may-set, not equality.
    constants: frozenset | None = None
    sources: frozenset = frozenset()
    producers: frozenset = frozenset()

    @staticmethod
    def const(n, rip=None):
        return Value(frozenset([n & MASK]), frozenset(),
                     frozenset() if rip is None else frozenset([rip]))

    @staticmethod
    def unknown(source='unknown', rip=None):
        return Value(None, frozenset([source]),
                     frozenset() if rip is None else frozenset([rip]))

    def at(self, rip):
        return Value(self.constants, self.sources, bounded(self.producers | {rip}, 32))

    def json(self):
        return dict(constants=None if self.constants is None else sorted(self.constants),
                    sources=sorted(self.sources), producer_rips=sorted(self.producers))


def bounded(values, limit):
    if 'widened' in values:
        return frozenset(['widened'])
    if -1 in values:
        return frozenset([-1])
    if len(values) > limit:
        return frozenset(['widened']) if any(isinstance(v, str) for v in values) else frozenset([-1])
    return frozenset(values)


def join(a, b):
    constants = None if a.constants is None or b.constants is None else a.constants | b.constants
    if constants is not None and len(constants) > 16:
        constants = None
        sources=a.sources | b.sources | {'finite-set-widened'}
    else:
        sources=a.sources | b.sources
    return Value(constants, bounded(sources, 12), bounded(a.producers | b.producers, 32))


def binary(a, b, op, rip):
    constants = None
    if a.constants is not None and b.constants is not None:
        try:
            results = {op(x, y) & MASK for x, y in product(a.constants, b.constants)}
            if len(results) <= 16:
                constants = frozenset(results)
        except (ValueError, OverflowError):
            pass
    return Value(constants, bounded(a.sources | b.sources, 12),
                 bounded(a.producers | b.producers | {rip}, 32))


def decoder():
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    return md


def row(i):
    return dict(rip=i.address, bytes_hex=i.bytes.hex(), mnemonic=i.mnemonic, operands=i.op_str)


def scan_executable(data, loads):
    """Account for every raw 0F30/0F32, including bytes inside other opcodes."""
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.skipdata = True
    sites, raw, roots, calls, segments, references, frame_flags = {}, {}, {}, [], [], [], []
    reference_targets={0xffffffff8062a960,0xffffffff80a19c30,0xffffffff811f192e,0xffffffff812c5ed2}
    for s in loads:
        if not s['flags'] & 1:
            continue
        base = s['vaddr']
        buf = data[s['offset']:s['offset'] + s['filesz']]
        candidates = []
        for opcode in (b'\x0f\x30', b'\x0f\x32'):
            at = buf.find(opcode)
            while at >= 0:
                candidates.append(base + at)
                at = buf.find(opcode, at + 1)
        candidates.sort()
        pending, recent, contexts, count, pseudo = 0, deque(maxlen=18), [], 0, 0
        roots[base] = 'executable-segment-start'
        for a, size, m, operands in md.disasm_lite(buf, base):
            count += 1
            pseudo += m == '.byte'
            code = buf[a-base:a-base+size]
            r = dict(rip=a, bytes_hex=code.hex(), mnemonic=m, operands=operands)
            for context in contexts[:]:
                context['after'].append(r)
                if len(context['after']) >= 18:
                    contexts.remove(context)
            if code == b'\x55' and buf[a-base:a-base+4] == b'\x55\x48\x89\xe5':
                roots[a] = 'frame-prologue-pattern'
            if m == 'sub' and operands == 'rsp, 0xe0':
                roots[a] = 'diagnostic-assembly-frame-pattern'
            if m == 'call' and operands.startswith('0x'):
                calls.append(dict(rip=a, target=int(operands, 16)))
            if m in ('call','jmp') and operands.startswith('0x') and int(operands,16) in reference_targets:
                references.append(dict(**r,target=int(operands,16)))
            if m in ('or','mov','bts','and','test') and '+ 0x88]' in operands and (
                    operands.endswith(', 8') or operands.endswith(', 3')):
                frame_flags.append(r)
            while pending < len(candidates) and candidates[pending] < a + size:
                candidate = candidates[pending]
                raw[candidate] = dict(rip=candidate, containing_instruction=r,
                    classification='instruction-boundary' if candidate == a and m in ('rdmsr','wrmsr')
                                   else 'inside-other-decoded-instruction-or-data')
                pending += 1
            if m in ('rdmsr', 'wrmsr'):
                entry = dict(**r, before=list(recent), after=[])
                sites[a] = entry
                contexts.append(entry)
            recent.append(r)
        for candidate in candidates[pending:]:
            raw[candidate] = dict(rip=candidate, classification='not-covered-by-linear-decoder')
        segments.append(dict(vaddr=base, bytes=len(buf), linear_records=count,
                             skipdata_records=pseudo, raw_opcode_candidates=len(candidates)))
    # Direct call destinations are useful anchors but are not authenticated symbols.
    for c in calls:
        if any(s['flags'] & 1 and s['vaddr'] <= c['target'] < s['vaddr']+s['filesz'] for s in loads):
            roots.setdefault(c['target'], 'direct-call-target')
    return dict(sites=sites, raw=raw, roots=roots, calls=calls, segments=segments,
                references=references,frame_flag_candidates=frame_flags)


class Flow:
    """Finite-set register propagation with conservative call/partial-write kills."""
    def __init__(self, data, loads, relocated_addresses=()):
        self.data, self.loads, self.md = data, loads, decoder()
        self.relocated_addresses=sorted(relocated_addresses)

    def bytes(self, at, size):
        s = next((s for s in self.loads if s['vaddr'] <= at and at+size <= s['vaddr']+s['filesz']), None)
        if s is None:
            return None
        off = s['offset'] + at-s['vaddr']
        return self.data[off:off+size]

    def instruction(self, at):
        segment=next((s for s in self.loads if s['vaddr'] <= at < s['vaddr']+s['filesz']),None)
        if segment is not None:
            buf=self.bytes(at,min(15,segment['vaddr']+segment['filesz']-at))
            return next(self.md.disasm(buf, at, count=1), None)
        return None

    def readreg(self, i, state, reg, size=8):
        name = i.reg_name(reg)
        v = state.get(ALIASES.get(name), Value.unknown('register:'+name))
        shift = 8 if name in ('ah','bh','ch','dh') else 0
        if size < 8:
            v = binary(v, Value.const(shift), lambda x,y: (x >> y) & ((1 << (size*8))-1), i.address)
        return v

    def address(self, i, state, op):
        m = op.mem
        result = Value.const(m.disp)
        if m.base:
            name = i.reg_name(m.base)
            base = Value.const(i.address+i.size) if name == 'rip' else self.readreg(i,state,m.base)
            result = binary(result, base, lambda x,y:x+y, i.address)
        if m.index:
            result = binary(result, binary(self.readreg(i,state,m.index), Value.const(m.scale),
                                          lambda x,y:x*y, i.address), lambda x,y:x+y, i.address)
        if m.segment:
            return Value.unknown('segmented-memory:'+i.reg_name(m.segment), i.address)
        return result

    def operand(self, i, state, op):
        if op.type == X86_OP_IMM:
            return Value.const(op.imm, i.address)
        if op.type == X86_OP_REG:
            return self.readreg(i, state, op.reg, op.size)
        if op.type == X86_OP_MEM:
            a = self.address(i,state,op)
            if a.constants is not None:
                values = []
                for at in a.constants:
                    s = next((s for s in self.loads if s['vaddr'] <= at and at+op.size <= s['vaddr']+s['filesz']),None)
                    # Writable ELF initializers are not runtime constants.
                    pos=bisect_right(self.relocated_addresses,at-8)
                    relocated=pos<len(self.relocated_addresses) and self.relocated_addresses[pos]<at+op.size
                    if s is None or s['flags'] & 2 or relocated:
                        return Value(None,frozenset(f'memory:{x:016x}' for x in a.constants),a.producers|{i.address})
                    values.append(int.from_bytes(self.bytes(at,op.size),'little'))
                return Value(frozenset(values),a.sources,a.producers|{i.address})
            return Value(None, bounded(a.sources | {'memory:'+i.op_str},12), a.producers|{i.address})
        return Value.unknown('unsupported-operand',i.address)

    def write(self, i, state, op, value):
        if op.type != X86_OP_REG:
            return
        name = i.reg_name(op.reg)
        root = ALIASES.get(name)
        if root is None:
            return
        if op.size >= 4:
            mask = (1 << (op.size*8))-1
            state[root] = binary(value,Value.const(mask),lambda x,y:x&y,i.address)
        else:
            # Losing a finite value here is preferable to inventing high bits.
            old = state.get(root,Value.unknown())
            shift = 8 if name in ('ah','bh','ch','dh') else 0
            mask = ((1 << (op.size*8))-1) << shift
            state[root] = binary(old,value,lambda x,y:(x & ~mask) | ((y << shift)&mask),i.address)

    def transfer(self, i, before):
        s = before.copy()
        m, ops, at = i.mnemonic, i.operands, i.address
        if m in ('mov','movabs','movzx','movsx','movsxd') and len(ops)==2:
            v = self.operand(i,before,ops[1])
            if m in ('movsx','movsxd'):
                bit = 1 << (ops[1].size*8-1)
                v = binary(v,Value.const(bit),lambda x,y:(x ^ y)-y,at)
            self.write(i,s,ops[0],v.at(at))
        elif m == 'lea' and len(ops)==2:
            self.write(i,s,ops[0],self.address(i,before,ops[1]).at(at))
        elif m in ('xor','sub') and len(ops)==2 and ops[0].type==X86_OP_REG and ops[1].type==X86_OP_REG and ops[0].reg==ops[1].reg:
            self.write(i,s,ops[0],Value.const(0,at))
        elif m in ('add','sub','or','and','xor','shl','sal','shr','sar','imul') and len(ops) in (2,3):
            a,b = (ops[0],ops[1]) if len(ops)==2 else (ops[1],ops[2])
            shiftmask=63 if ops[0].size==8 else 31
            operations = dict(add=lambda x,y:x+y, sub=lambda x,y:x-y, **{'or':lambda x,y:x|y,
                'and':lambda x,y:x&y,'xor':lambda x,y:x^y}, shl=lambda x,y:x<<(y&shiftmask),
                sal=lambda x,y:x<<(y&shiftmask),shr=lambda x,y:x>>(y&shiftmask),
                sar=lambda x,y:((x ^ (1<<(a.size*8-1)))-(1<<(a.size*8-1)))>>(y&shiftmask),imul=lambda x,y:x*y)
            self.write(i,s,ops[0],binary(self.operand(i,before,a),self.operand(i,before,b),operations[m],at))
        elif m in ('inc','dec','not','neg') and len(ops)==1:
            fn = dict(inc=lambda x,y:x+1,dec=lambda x,y:x-1,**{'not':lambda x,y:~x},neg=lambda x,y:-x)[m]
            self.write(i,s,ops[0],binary(self.operand(i,before,ops[0]),Value.const(0),fn,at))
        elif m.startswith('cmov') and len(ops)==2:
            self.write(i,s,ops[0],join(self.operand(i,before,ops[0]),self.operand(i,before,ops[1])).at(at))
        elif m == 'rdmsr':
            index=before['rcx'].json()
            for r in ('rax','rdx'):
                s[r]=Value.unknown('rdmsr@'+hex(at)+':'+str(index['constants']),at)
        elif m == 'cpuid':
            leaf = before['rax'].json()['constants']
            sub = before['rcx'].json()['constants']
            for r in ('rax','rbx','rcx','rdx'):
                s[r]=Value.unknown(f'cpuid:{leaf}:{sub}:{r}@{at:x}',at)
        elif m == 'call':
            for r in VOLATILE:
                s[r]=Value.unknown(f'call-clobber@{at:x}:{r}',at)
        else:
            try:
                _, written = i.regs_access()
            except Exception:
                written=[]
            for reg in written:
                name=i.reg_name(reg)
                if name in ALIASES:
                    s[ALIASES[name]]=Value.unknown(f'{m}@{at:x}',at)
        return s

    def analyze(self, start, end, initial=None, max_updates=100000):
        initial = initial or {r:Value.unknown('entry:'+r) for r in REGS}
        states, instructions, edges, escapes = {start:initial}, {}, {}, set()
        queue, updates = deque([start]), 0
        while queue:
            at=queue.popleft(); updates+=1
            if updates>max_updates:
                escapes.add((at,'dataflow-update-limit'));break
            i=self.instruction(at)
            if i is None:
                escapes.add((at,'decode-failed'));continue
            instructions[at]=i
            outgoing=self.transfer(i,states[at])
            m=i.mnemonic
            if m in ('ret','retf','iretq','iretd','ud2','hlt'):
                successors=[]
            elif m.startswith('j') or m.startswith('loop'):
                if i.operands and i.operands[0].type==X86_OP_IMM:
                    successors=[i.operands[0].imm&MASK]
                else:
                    v=self.operand(i,states[at],i.operands[0])
                    successors=list(v.constants or [])
                    if v.constants is None:escapes.add((at,'unresolved-indirect-jump'))
                if m!='jmp':successors.append(at+i.size)
            else:
                successors=[at+i.size]
            edges[at]=successors
            for target in successors:
                if not start<=target<end:
                    escapes.add((at,'transfer-outside-inferred-region:'+hex(target)));continue
                merged=outgoing if target not in states else {r:join(states[target][r],outgoing[r]) for r in REGS}
                if target not in states or merged!=states[target]:
                    states[target]=merged.copy();queue.append(target)
        return dict(states=states,instructions=instructions,edges=edges,escapes=sorted(escapes),updates=updates)


def assigned_region(roots, rip, end):
    at=bisect_right(roots,rip)-1
    return roots[at], roots[at+1] if at+1<len(roots) else end


def msr_record(i, state):
    value = binary(state['rdx'],Value.const(32),lambda x,y:(x&0xffffffff)<<y,i.address)
    value = binary(value,state['rax'],lambda x,y:x|(y&0xffffffff),i.address)
    # ECX, not all 64 bits of RCX, selects the MSR.
    index = binary(state['rcx'],Value.const(0xffffffff),lambda x,y:x&y,i.address)
    return dict(**row(i),operation='read' if i.mnemonic=='rdmsr' else 'write',
                index=index.json(),write_value=value.json() if i.mnemonic=='wrmsr' else None,
                expected_read_value='unknown hardware state' if i.mnemonic=='rdmsr' else None)
