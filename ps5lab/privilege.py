"""Bounded, source-bound two-CPU CPL3 probes and independent host validation."""
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from .boot import validate_profile, validate_images
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json

SOURCES = ('guest/privilege/probe.asm', 'guest/privilege/protocol.inc',
           'guest/privilege/platform.inc', 'guest/smp/ap-start.asm', 'guest/boot/loader.asm')
EXPECTED = [(14, 5), (13, 0), (13, 0x40a), (13, 0), (14, 6),
            (14, 7), (14, 21), (14, 6), (13, 0), (14, 2), (14, 7)]
FAULT_NAMES = ('supervisor-read', 'privileged-cli', 'gate-dpl', 'noncanonical-data',
               'user-guard', 'readonly-stack', 'nx-execute', 'peer-user-stack',
               'noncanonical-iret', 'kernel-stack-guard', 'peer-kernel-write')


def build_privilege():
    profile = validate_profile(json.loads((ROOT/'configs/boot/lab-dmap.json').read_text()))
    output = ROOT/'build/privilege'
    output.mkdir(parents=True, exist_ok=True)
    m = profile['memory']
    constants = {k.upper(): int(v) for k, v in m.items()}
    constants.update(DMAP_PML4=(m['dmap_base'] >> 39) & 511,
                     DMAP_PDPT=(m['dmap_base'] >> 30) & 511, KERNEL_BYTES=0)
    nasm = tool('nasm', [])
    commands = []
    for source, name in ((SOURCES[3], 'ap-start'), (SOURCES[0], 'kernel'), (SOURCES[4], 'loader')):
        (output/'layout.inc').write_text(''.join(f'{k} equ {v:#x}\n' for k, v in constants.items()))
        argv = [nasm, '-Werror', '-f', 'bin', '-I', output.as_posix()+'/', '-I',
                (ROOT/'guest/privilege').as_posix()+'/', str(ROOT/source), '-o', str(output/f'{name}.bin'),
                '-l', str(output/f'{name}.lst')]
        commands.append(argv)
        result = subprocess.run(argv, capture_output=True, timeout=30)
        (output/'build.log').write_bytes(result.stdout+result.stderr)
        if result.returncode:
            raise RuntimeError(result.stderr.decode(errors='replace'))
        if name == 'kernel':
            constants['KERNEL_BYTES'] = (output/'kernel.bin').stat().st_size
    images = {'contract': profile['contract']}
    for name in ('kernel', 'loader'):
        p = output/f'{name}.bin'
        images[name] = dict(path=str(p), bytes=p.stat().st_size, sha256=sha256(p),
                            provenance='independently authored x86-64 privilege probe')
    write_json(output/'images.json', images)
    validate_images(profile, output/'images.json')
    code = (output/'kernel.bin').read_bytes()
    meta = code.index(b'P9META01')+8
    entry, failure, offset = struct.unpack_from('<3Q', code, meta)
    faults = [dict(zip(('vector', 'error', 'rip', 'resume', 'cr2_kind'),
                       struct.unpack_from('<5Q', code, offset+i*40))) for i in range(len(EXPECTED))]
    if [(r['vector'], r['error']) for r in faults] != EXPECTED:
        raise ValueError('Guest fault definitions disagree with architectural expectations')
    write_json(output/'build.json', dict(commands=commands, entry=entry, failure=failure, faults=faults,
        source_sha256={p: sha256(ROOT/p) for p in (*SOURCES, 'ps5lab/privilege.py')}))
    return output


def decode(raw, users):
    if len(raw) != 0x3000 or raw[:8] != b'P9RING01' or len(users) != 0x2000:
        raise ValueError('Invalid privilege capture size or magic')
    cpus = []
    fields = {'role': 0, 'online': 8, 'ktop': 16, 'ist_top': 24, 'cr3': 32, 'current': 40,
              'ticks': 48, 'fault_count': 56, 'done': 64, 'utop': 72, 'outer': 80,
              'irq_rsp': 128, 'sys_rsp': 136, 'user_rsp': 144, 'sys_flags': 152, 'tr': 160,
              'guard': 168, 'data_phys': 176, 'user_pt': 184, 'kernel_sys_flags': 192,
              'restores': 200, 'timer_rsp': 208}
    qword = lambda b, off: struct.unpack_from('<Q', b, off)[0]
    for i in range(2):
        page = raw[(i+1)*0x1000:(i+2)*0x1000]
        row = {k: qword(page, v) for k, v in fields.items()}
        row['syscalls'] = list(struct.unpack_from('<2Q', page, 96))
        row['int_calls'] = list(struct.unpack_from('<2Q', page, 112))
        row['contexts'] = [list(struct.unpack_from('<22Q', page, 0x800+t*0x100)) for t in range(2)]
        row['faults'] = [dict(zip(('vector', 'error', 'rip', 'cs', 'flags', 'rsp', 'ss', 'cr2',
                                  'entry_rsp', 'kernel_gs'), struct.unpack_from('<10Q', page, 0xa00+j*80)))
                         for j in range(len(EXPECTED))]
        data = users[i*0x1000:(i+1)*0x1000]
        row['user_role'] = qword(data, 0)
        row['epoch'] = qword(data, 8)
        row['progress'] = [qword(data, 0x40+t*8) for t in range(2)]
        row['syscall_before_swapgs'] = list(struct.unpack_from('<3Q', data, 0x108))
        row['tss'] = dict(rsp0=qword(page, 0x504), ist1=qword(page, 0x524), ist2=qword(page, 0x52c),
                          bitmap=struct.unpack_from('<H', page, 0x566)[0])
        row['gdt'] = page[0x400:0x438].hex()
        row['kernel_marker'] = qword(page, 0x300)
        cpus.append(row)
    return dict(state=qword(raw, 8), failure_rsp=qword(raw, 16), failure_cpu=qword(raw, 32), cpus=cpus)


def verify(snapshot, build, trace, registers, tables):
    checks = {'guest_complete': snapshot['state'] == 2}
    blocks = {int(i): s for i, s in re.findall(r'CPU#(\d+)\n(.*?)(?=\nCPU#|\Z)', registers.replace('\r', ''), re.S)}
    trace_frames = [(int(v, 16), int(e, 16), int(cpl), int(cs, 16), int(ip, 16))
                    for v, e, cpl, cs, ip in re.findall(
                        r'v=([0-9a-f]+) e=([0-9a-f]+).*?cpl=(\d).*?IP=([0-9a-f]+):([0-9a-f]+)', trace)]
    entries = list(re.finditer(r'(?m)^\s*\d+: v=[0-9a-f]+ e=[0-9a-f]+[^\n]*\n', trace))
    events = [trace[m.start():entries[n+1].start() if n+1 < len(entries) else len(trace)] for n, m in enumerate(entries)]
    for i, row in enumerate(snapshot['cpus']):
        slot, ktop, itop, root = 0x61000+i*0x1000, (0x98000, 0x78000)[i], (0x6a000, 0x6f000)[i], 0x180000+i*0x10000
        checks[f'cpu{i}_private_architecture'] = (row['role'] == row['user_role'] == i and row['online'] == row['done'] == 1
            and row['ktop'] == row['tss']['rsp0'] == ktop and row['ist_top'] == row['tss']['ist1'] == itop
            and row['tss']['ist2'] == (0x168000, 0x16d000)[i] and row['tr'] == 0x28 and row['tss']['bitmap'] == 104
            and row['cr3'] == root and row['data_phys'] == 0x500000+i*4096
            and row['kernel_marker'] == 0xc0c0c0c000000000+i)
        gdt = bytes.fromhex(row['gdt'])
        descriptor = int.from_bytes(gdt[40:48], 'little')
        tss_base = ((descriptor >> 16) & 0xffff) | ((descriptor >> 32) & 0xff) << 16 | ((descriptor >> 56) & 0xff) << 24
        tss_base |= int.from_bytes(gdt[48:52], 'little') << 32
        checks[f'cpu{i}_gdt_tss_descriptor'] = (tss_base == slot+0x500 and descriptor & 0xffff == 103
            and (descriptor >> 40) & 0xff == 0x8b
            and all((int.from_bytes(gdt[n*8:n*8+8], 'little') & ~(1 << 40)) == value
                    for n, value in enumerate((0, 0x00af9a000000ffff, 0x00cf92000000ffff,
                                              0x00cff2000000ffff, 0x00affa000000ffff))))
        regs = blocks.get((0, 3)[i], '')
        checks[f'cpu{i}_qmp_state'] = (f'CR3={root:016x}' in regs and f'{slot:016x}' in regs
            and re.search(r'TR =0028 '+f'{slot+0x500:016x}', regs) is not None
            and re.search(r'GS =[0-9a-f]+ '+f'{slot:016x}', regs) is not None
            and re.search(r'FS =[0-9a-f]+ 0000000000500000', regs) is not None)
        checks[f'cpu{i}_rsp0_switch'] = row['irq_rsp'] == row['sys_rsp'] == row['timer_rsp'] == ktop-176
        checks[f'cpu{i}_preemption'] = (row['ticks'] == row['restores']+1 >= 20 and row['epoch'] == row['ticks']
            and min(row['progress']) > 0 and min(row['syscalls']) >= 2 and min(row['int_calls']) >= 2)
        checks[f'cpu{i}_syscall_explicit_stack_gs'] = (row['syscall_before_swapgs'][0] in
            (row['utop'], row['utop']+0x10000) and row['syscall_before_swapgs'][1] & 0x200 != 0
            and 0x400000 <= row['syscall_before_swapgs'][2] < 0x401000 and row['kernel_sys_flags'] & 0x44700 == 0)
        for t, frame in enumerate(row['contexts']):
            checks[f'cpu{i}_context{t}_restored'] = (frame[0] == t and frame[1] == i
                and frame[2] == 0x1313131313131300+t and frame[3] == 0x1212121212121200+t
                and frame[11] == 0xb0b0b0b0b0b0b000+t and frame[10] > 0
                and frame[18] == 0x23 and frame[21] == 0x1b and frame[20] == row['utop']+t*0x10000
                and 0x400000 <= frame[17] < 0x401000
                and all(frame[n] == 0xa0a0a0a000000000+n*0x100+t for n in range(5, 10))
                and frame[12] == 0xd0d0d0d000000000+t)
        checks[f'cpu{i}_fault_count'] = row['fault_count'] == len(EXPECTED)
        for j, (fault, expect) in enumerate(zip(row['faults'], build['faults'])):
            user_fault = j < 8 or j == 10
            cpl, cs = (3, 0x23) if user_fault else (0, 8)
            kind = expect['cr2_kind']
            cr2 = {1: slot, 2: row['guard'], 3: row['utop']-8, 4: 0x511000+(1-i)*0x20000,
                   5: (0x94000, 0x70000)[i], 6: 0x61300+(1-i)*0x1000}.get(kind, kind)
            checks[f'cpu{i}_{FAULT_NAMES[j]}'] = (fault['vector'] == EXPECTED[j][0]
                and fault['error'] == EXPECTED[j][1] and fault['rip'] == expect['rip']
                and fault['cs'] == cs and fault['ss'] == (0x1b if user_fault else (0x10 if j == 8 else 0))
                and fault['entry_rsp'] == itop-176 and fault['kernel_gs'] == slot
                and (kind == 0 or fault['cr2'] == cr2)
                and fault['rsp'] == (ktop-216 if j == 8 else ((0x94008, 0x70008)[i] if j == 9 else row['utop']))
                and any(f'v={fault["vector"]:02x} e={fault["error"]:04x}' in event.splitlines()[0]
                    and f'cpl={cpl}' in event.splitlines()[0] and f'IP={cs:04x}:{fault["rip"]:016x}' in event.splitlines()[0]
                    and f'CR3={root:016x}' in event for event in events))
        checks[f'cpu{i}_timer_trace'] = sum('v=40 ' in text.splitlines()[0] and f'CR3={root:016x}' in text
            and 'cpl=3' in text.splitlines()[0] for text in events) == row['ticks']
        # Actual page-table entries, not only mailbox claims. Mask accessed/dirty bits.
        pt = tables[i]
        u64 = lambda off: struct.unpack_from('<Q', pt, off)[0] & ~0x60
        checks[f'cpu{i}_page_permissions'] = (u64(0) == root+0x1007 and u64(0x1000) == root+0x2007
            and u64(0x2000) == 0x1a0003 and u64(0x2010) == root+0x3007
            and u64(0x3000) == 0x400005 and u64(0x3800) == 0x8000000000500007+i*4096
            and all(u64(0x3000+(0x111+(1-i)*0x20+t*16)*8) == 0 for t in range(2))
            and all(u64(0x3000+(0x110+i*0x20+t*16)*8) == 0 for t in range(2))
            and all(u64(0x3000+(0x111+i*0x20+t*16)*8) == 0x8000000000511007+i*0x20000+t*0x10000 for t in range(2)))
    checks['two_qmp_cpus'] = sorted(blocks) == [0, 3]
    checks['timer_interrupts_observed'] = trace.count('Servicing hardware INT=0x40') >= 40
    checks['no_double_fault'] = not any(v == 8 for v, *_ in trace_frames)
    low = tables[2]
    checks['kernel_guards_unmapped'] = all(struct.unpack_from('<Q', low, (g >> 12)*8)[0] == 0
        for g in (0x94000, 0x70000, 0x65000, 0x6a000, 0x163000, 0x168000))
    checks['kernel_context_supervisor_only'] = all(struct.unpack_from('<Q', low, page*8)[0] & 7 == 3 for page in (0x61, 0x62))
    return dict(passed=all(checks.values()), checks={k: bool(v) for k, v in checks.items()})


def run_privilege(qemu, label='custom', thread='multi', output=None):
    output = output or build_privilege()
    run = new_run('privilege-'+label)
    for name in ('kernel.bin', 'loader.bin', 'ap-start.bin', 'images.json', 'build.json', 'layout.inc', 'kernel.lst'):
        shutil.copyfile(output/name, run/name)
    argv = ['-machine', 'pc-i440fx-11.0', '-accel', f'tcg,thread={thread}', '-cpu', 'EPYC',
            '-smp', '1,maxcpus=4,sockets=4,cores=1,threads=1', '-device', 'EPYC-x86_64-cpu,apic-id=3',
            '-m', '768', '-nodefaults', '-nic', 'none', '-display', 'none', '-monitor', 'none',
            '-kernel', str(run/'loader.bin'), '-initrd', str(run/'kernel.bin'), '-S', '-no-reboot',
            '-chardev', 'file,id=debug,path=debugcon.log', '-device', 'isa-debugcon,iobase=0x402,chardev=debug',
            '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-d', 'int,cpu_reset,guest_errors,unimp', '-D', 'qemu-trace.log']
    report = dict(passed=False, run_dir=str(run), label=label, thread=thread, sony_execution_verified=False)
    try:
        with QemuSession(str(Path(qemu).resolve(strict=True)), run, argv, qtest=True) as session:
            report['qmp_cpus'] = session.qmp('query-cpus-fast')
            session.qmp('cont')
            deadline = time.monotonic()+15
            failure_seen = None
            while True:
                console = (run/'debugcon.log').read_text(errors='replace') if (run/'debugcon.log').exists() else ''
                if 'RING:PASS' in console:
                    break
                if 'RING:FAIL' in console:
                    failure_seen = failure_seen or time.monotonic()
                    # Allow the peer to preserve its own failure too, bounded.
                    if console.count('RING:FAIL') >= 2 or time.monotonic()-failure_seen > .25:
                        break
                if session.proc.poll() is not None or time.monotonic() > deadline:
                    report['timeout'] = True
                    break
                if (run/'qemu-trace.log').exists() and (run/'qemu-trace.log').stat().st_size > 64*1024*1024:
                    report['trace_limit'] = True
                    break
                time.sleep(.01)
            if session.proc.poll() is None:
                session.qmp('stop')
                read = lambda a, n: bytes.fromhex(session.qtest(f'read {a:#x} {n:#x}').removeprefix('0x'))
                raw, users = read(0x60000, 0x3000), read(0x500000, 0x2000)
                (run/'mailbox.bin').write_bytes(raw)
                (run/'users.bin').write_bytes(users)
                report['snapshot'] = decode(raw, users)
                tables = [read(0x180000+i*0x10000, 0x4000) for i in range(2)] + [read(0x1a0000, 0x1000)]
                for i, data in enumerate(tables):
                    (run/f'tables{i}.bin').write_bytes(data)
                report['registers'] = session.qmp('human-monitor-command', {'command-line': 'info registers -a'})
                session.qtest('writel 0x600f4 1')
                session.qmp('cont')
                if not report.get('timeout') and not report.get('trace_limit'):
                    report['exit_code'] = session.proc.wait(timeout=5)
        if 'snapshot' in report:
            report['validation'] = verify(report['snapshot'], json.loads((run/'build.json').read_text()),
                (run/'qemu-trace.log').read_text(errors='replace'), report['registers'], tables)
            report['passed'] = report['validation']['passed'] and report.get('exit_code') == 33
    except Exception as exc:
        report['error'] = f'{type(exc).__name__}: {exc}'
    write_json(run/'report.json', report)
    return report
