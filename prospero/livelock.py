# SPDX-License-Identifier: MIT
"""Detect user-mode livelocks from periodic QEMU register samples.

handoff-12 found ShellUI's JavaScript engine stuck because two vCPUs spun forever in a user-mode
lock loop; that took manual `info registers -a` sampling late in a run.  This module turns the
same read-only observation into an automatic one: the launcher samples all vCPUs every few
seconds, and a vCPU that stays in user mode (CPL 3) in the same address space with its RIP inside
a small window for N consecutive samples is reported once, with the registers seen.

It never changes guest state; it reads the HMP text QEMU already prints.
"""
import re

_CPU = re.compile(r'^CPU#(\d+)', re.M)
_REG = re.compile(r'\b([A-Z][A-Z0-9]{1,3})=([0-9a-f]{8,16})\b')
_CPL = re.compile(r'\bCPL=(\d)')
_HLT = re.compile(r'\bHLT=(\d)')
_FS = re.compile(r'^FS =[0-9a-f]{4} ([0-9a-f]{16})', re.M)


def parse_registers(text):
    """One dict per CPU block of `info registers -a`: cpu, rip, cr3, cpl, halted, regs."""
    starts = [(m.start(), int(m.group(1))) for m in _CPU.finditer(text)]
    if not starts and 'RIP=' in text:        # plain `info registers` (one CPU, no header)
        starts = [(0, 0)]
    out = []
    for i, (at, cpu) in enumerate(starts):
        block = text[at:starts[i + 1][0] if i + 1 < len(starts) else len(text)]
        regs = {k: int(v, 16) for k, v in _REG.findall(block)}
        if 'RIP' not in regs:
            continue
        cpl = _CPL.search(block)
        hlt = _HLT.search(block)
        fs = _FS.search(block)
        if fs:
            regs['FS_BASE'] = int(fs.group(1), 16)
        out.append(dict(cpu=cpu, rip=regs['RIP'], cr3=regs.get('CR3'),
                        cpl=int(cpl.group(1)) if cpl else None,
                        halted=bool(hlt and hlt.group(1) == '1'), regs=regs))
    return out


class LivelockWatch:
    """Track consecutive samples per vCPU; report a spin once per (cr3, rip window)."""

    def __init__(self, samples=6, window=0x80):
        self.samples = samples
        self.window = window
        self.runs = {}          # cpu -> dict(cr3, anchor, count, first, last, rips)
        self.reported = set()   # (cr3, anchor // window)

    def update(self, cpus, when):
        """Feed one parse_registers() result taken at time `when`; return new findings."""
        found = []
        for c in cpus:
            if c['cpl'] != 3 or c['halted']:
                self.runs.pop(c['cpu'], None)
                continue
            run = self.runs.get(c['cpu'])
            if run and run['cr3'] == c['cr3'] and abs(c['rip'] - run['anchor']) < self.window:
                run['count'] += 1
                run['last'] = when
                run['rips'].add(c['rip'])
            else:
                run = dict(cr3=c['cr3'], anchor=c['rip'], count=1, first=when, last=when,
                           rips={c['rip']})
                self.runs[c['cpu']] = run
            key = (run['cr3'], run['anchor'] // self.window)
            if run['count'] >= self.samples and key not in self.reported:
                self.reported.add(key)
                regs = c['regs']
                found.append(dict(cpu=c['cpu'], cr3='%#x' % (run['cr3'] or 0),
                                  rip='%#x' % c['rip'],
                                  rips=['%#x' % r for r in sorted(run['rips'])],
                                  samples=run['count'], first=round(run['first'], 3),
                                  last=round(when, 3),
                                  page_offset='%#x' % (c['rip'] & 0x3fff),
                                  regs={k: '%#x' % regs[k] for k in
                                        ('RAX', 'RBX', 'RCX', 'RDX', 'RSI', 'RDI', 'RSP', 'RBP')
                                        if k in regs},
                                  fs_base='%#x' % regs['FS_BASE'] if 'FS_BASE' in regs else None))
        return found
