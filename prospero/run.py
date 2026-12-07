"""Standalone Prospero boot launcher.

    python -m prospero.run --qemu BUILD/qemu-system-x86_64 [options]

QEMU executes the guest continuously.  The launcher only prepares the
initial memory image (once, cached by content), starts QEMU, observes it
through QMP and the prospero-mon plugin, and writes a bounded summary.
It never changes guest registers or memory after start.
"""
import argparse
import datetime as dt
import hashlib
import gzip
import json
import os
import platform
import re
import select
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# The kernel image is user supplied and never distributed. Set PROSPERO_KERNEL or pass --kernel.
DEFAULT_KERNEL = os.environ.get('PROSPERO_KERNEL', '')
DEFAULT_PROFILE = ROOT / 'prospero/boot/profiles/pc-i440fx-16g.json'
DEFAULT_MILESTONES = ROOT / 'prospero/boot/milestones-0700.txt'


def gpu_rom_arguments(manifest, extra):
    rom = manifest.get('legacy_gpu_rom')
    if not rom:
        return []
    prefix = 'prospero-gpu.device-id='
    settings = [extra[i + 1][len(prefix):] for i, arg in enumerate(extra[:-1])
                if arg == '-global' and extra[i + 1].startswith(prefix)]
    settings += [arg[len('-global=' + prefix):] for arg in extra
                 if arg.startswith('-global=' + prefix)]
    device = rom['device']
    if any(int(value, 0) != device for value in settings):
        raise ValueError(f'GPU device ID must match captured ATOM ROM ({device:#06x})')
    return [] if settings else ['-global', f'{prefix}{device:#06x}']


class Qmp:
    """QMP client with its own line buffer (safe with poll timeouts)."""

    def __init__(self, port, timeout=30):
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=5)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.1)
        self.buf = b''
        self.events = []                  # bounded: only the last 64 kept
        self._read()
        self.cmd('qmp_capabilities')

    def _line(self, timeout):
        while b'\n' not in self.buf:
            ready, _, _ = select.select([self.sock], [], [], timeout)
            if not ready:
                return None
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError('QMP closed')
            self.buf += data
        line, self.buf = self.buf.split(b'\n', 1)
        return json.loads(line)

    def _read(self):
        while True:
            msg = self._line(60)
            if msg is None:
                raise TimeoutError('QMP reply timeout')
            if 'event' in msg:
                self.events = (self.events + [msg])[-64:]
                continue
            return msg

    def cmd(self, name, **args):
        self.sock.sendall((json.dumps({'execute': name, **({'arguments': args} if args else {})}) + '\n').encode())
        reply = self._read()
        if 'error' in reply:
            raise RuntimeError('%s: %s' % (name, reply['error']))
        return reply['return']

    def hmp(self, text, cpu_index=None):
        kw = {'command-line': text}
        ci = getattr(self, 'cpu_index', None) if cpu_index is None else cpu_index
        if ci is not None:
            kw['cpu-index'] = ci
        return self.cmd('human-monitor-command', **kw)

    def poll_events(self, timeout):
        msg = self._line(timeout)
        if msg and 'event' in msg:
            self.events = (self.events + [msg])[-64:]
            return msg
        return None


class Rsp:
    """Minimal GDB remote client for --break (targeted debugging only)."""

    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=30)

    def packet(self, body, wait=True):
        data = body.encode()
        self.sock.sendall(b'$' + data + b'#%02x' % (sum(data) & 0xff))
        return self.reply(timeout=30) if wait else None

    def reply(self, timeout=None):
        self.sock.settimeout(timeout)
        buf = b''
        while True:
            c = self.sock.recv(1)
            if not c:
                raise ConnectionError('gdbstub closed')
            if c == b'$':
                buf = b''
                while not buf.endswith(b'#'):
                    buf += self.sock.recv(1)
                self.sock.recv(2)
                self.sock.sendall(b'+')
                return buf[:-1].decode()


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def prepare_inputs(args):
    from prospero.boot import handoff
    kernel = Path(args.kernel)
    key = hashlib.sha256()
    for part in (kernel.read_bytes(), Path(args.profile).read_bytes(),
                 (ROOT / 'prospero/boot/handoff.py').read_bytes(), (ROOT / 'prospero/boot/loader.S').read_bytes(),
                 str(args.mpbs_selector).encode()):
        key.update(hashlib.sha256(part).digest())
    gpu_rom = handoff.gpu_rom_input(json.loads(Path(args.profile).read_text()),args.profile)
    if gpu_rom is not None:
        key.update(hashlib.sha256(gpu_rom[0]).digest())
    if args.kenv:
        key.update(hashlib.sha256(('|'.join(args.kenv)).encode()).digest())
    cache = Path(args.cache) / key.hexdigest()[:16]
    manifest_path = cache / 'manifest.json'
    if not (manifest_path.exists() and (cache / 'loader.json').exists()):
        tmp = cache.with_name(cache.name + '.tmp')
        shutil.rmtree(tmp, ignore_errors=True)
        manifest = handoff.generate(kernel, args.profile, tmp, mpbs_selector=args.mpbs_selector)
        loader = handoff.build_loader(manifest, tmp, cc=args.cc, ld=args.ld)
        if args.kenv:
            ev = tmp / 'environment.bin'; data = bytearray(ev.read_bytes())
            raw = b''.join((s + '\0').encode('ascii') for s in args.kenv) + b'\0'
            assert len(raw) <= len(data)
            data[:len(raw)] = raw
            ev.write_bytes(data)
        (tmp / 'loader.json').write_text(json.dumps(loader))
        shutil.rmtree(cache, ignore_errors=True)
        tmp.rename(cache)
    return cache, json.loads(manifest_path.read_text()), json.loads((cache / 'loader.json').read_text())


def rss_bytes(pid):
    """Resident set size of QEMU (Linux /proc; None elsewhere)."""
    try:
        for line in open('/proc/%d/status' % pid):
            if line.startswith('VmRSS:'):
                return int(line.split()[1]) * 1024
    except OSError:
        return None
    return None


def dir_bytes(path):
    return sum(p.stat().st_size for p in Path(path).rglob('*') if p.is_file())


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--qemu', required=True)
    p.add_argument('--plugin', help='prospero-mon plugin (default: next to QEMU build)')
    p.add_argument('--bios-dir', help='QEMU firmware directory (-L)')
    p.add_argument('--kernel', default=DEFAULT_KERNEL, required=not DEFAULT_KERNEL,
                   help='locally supplied, lawfully obtained kernel image (env PROSPERO_KERNEL)')
    p.add_argument('--profile', default=str(DEFAULT_PROFILE))
    p.add_argument('--milestones', default=str(DEFAULT_MILESTONES))
    p.add_argument('--cache', default=str(ROOT / 'build/prospero-boot'))
    p.add_argument('--out', help='run directory (default runs/prospero-<time>)')
    p.add_argument('--timeout', type=float, default=600, help='wall-clock limit in seconds')
    p.add_argument('--budget-mib', type=float, default=100, help='diagnostic output budget per run')
    p.add_argument('--mpbs-selector', type=lambda v: int(v, 0), default=0x20)
    p.add_argument('--system-ex-img', type=Path,
                   help='attach a read-only /system_ex FAT32 image as salina-usb1 (/dev/da2)')
    p.add_argument('--kenv', action='append', default=[],
                   help='KEY=VALUE entry written into the FreeBSD kernel environment page (MODINFOMD_ENVP)')
    p.add_argument('--probe-phys', action='append', default=[],
                   help='NAME:HEXADDR:NBYTES physical-memory probe captured into summary (experimental)')
    p.add_argument('--hv-unsupported', choices=('stop', 'ud'), default='stop')
    p.add_argument('--icount', help='e.g. shift=0 for deterministic virtual time (slower)')
    p.add_argument('--no-reserve', action='store_true', default=platform.system() == 'Linux',
                   help='map guest RAM with MAP_NORESERVE (Linux; default there)')
    p.add_argument('--checkpoint', help='on stop/timeout save the full VM state to this file (opt-in, large)')
    p.add_argument('--resume', help='continue from a checkpoint written by --checkpoint')
    p.add_argument('--stop-at-milestone', help='pause when this milestone is first logged')
    p.add_argument('--break', dest='breakpoints', action='append', default=[],
                   help='hex guest address: stop there via gdbstub hardware breakpoint (debugging)')
    p.add_argument('--keep-running-after-panic', action='store_true',
                   help='do not stop when the console shows a kernel panic')
    p.add_argument('--stop-on-console', action='append', default=[],
                   help='regex pattern on console.log: stop after --stop-grace seconds when matched')
    p.add_argument('--stop-grace', type=float, default=2.0,
                   help='seconds to wait after --stop-on-console match before stopping (default: 2.0)')
    p.add_argument('--dump-pid', type=lambda s: int(s, 0), default=None,
                   help='at final stop, walk allproc (0xffffffff83e45d50) and dump threads of this PID')
    p.add_argument('--uart-archive', default=os.environ.get('PROSPERO_UART_ARCHIVE', str(ROOT / 'runs' / 'uart-logs')),
                   help='every run copies its raw console log here (timestamped)')
    p.add_argument('--watch', dest='watchpoints', action='append', default=[],
                   help='hex guest virtual address: stop on an 8-byte write there '
                        '(gdbstub hardware watchpoint, debugging)')
    p.add_argument('--break-hits', type=int, default=1,
                   help='with --break: record HMP output at each of the first N hits, then stop')
    p.add_argument('--smp', default='1',
                   help='-smp value (the console has 8 cores / 16 threads)')
    p.add_argument('--display', default='none',
                   help='QEMU -display backend (default: none; e.g. sdl)')
    p.add_argument('--qemu-arg', action='append', default=[],
                   help='extra QEMU argument (e.g. -global prospero-gpu.device-id=0x13e9)')
    p.add_argument('--hmp', action='append', default=[],
                   help='HMP command run when execution stops (debugging, output kept in summary)')
    p.add_argument('--follow', action='append', default=[], metavar='REG+HEXOFF:HMP',
                   help='at each breakpoint hit, read the pointer at REG+OFF and run HMP with {p} replaced')
    p.add_argument('--walk', action='append', default=[], metavar='HEXVA',
                   help='4-level page-table walk of a guest virtual address at final stop (read-only)')
    p.add_argument('--read-hit-memory', action='append', default=[], metavar='NAME:REG:BYTES',
                   help='read at final stop from a logged milestone register (1..256 bytes)')
    p.add_argument('--trace', default='guest_errors,unimp', help='QEMU -d categories (bounded by budget)')
    p.add_argument('--cc', default=os.environ.get('CC') or
                   ((shutil.which('clang') or 'clang.exe') if os.name == 'nt' else 'gcc'))
    p.add_argument('--ld', default=os.environ.get('LD') or
                   ((shutil.which('ld.lld') or 'ld.lld.exe') if os.name == 'nt' else 'ld'))
    args = p.parse_args(argv)
    if args.system_ex_img and not args.system_ex_img.is_file():
        p.error('--system-ex-img image does not exist')

    qemu = Path(args.qemu).resolve()
    plugin = Path(args.plugin) if args.plugin else next(
        (x for x in (qemu.parent / 'contrib/plugins').glob('*prospero-mon.*') if x.suffix in ('.so', '.dll')), None)
    bios = args.bios_dir or (str(qemu.parent / 'pc-bios') if (qemu.parent / 'pc-bios').is_dir() else None)
    stamp = dt.datetime.now().strftime('%Y%m%d-%H%M%S')
    run = Path(args.out or ROOT / 'runs' / ('prospero-' + stamp)).resolve()
    run.mkdir(parents=True, exist_ok=False)
    cache, manifest, loader = prepare_inputs(args)
    try:
        rom_args = gpu_rom_arguments(manifest, args.qemu_arg)
    except ValueError as error:
        p.error(str(error))

    milestones = run / 'milestones.txt'
    milestones.write_text(Path(args.milestones).read_text() +
                          '%x loader-exception-stop\n%x loader-e820-mismatch\n' %
                          (loader['exception_stop'], loader['e820_mismatch']))
    qmp_port = free_port()
    ram = manifest['ram_bytes']
    backend = 'memory-backend-ram,id=ram,size=%d' % ram + (',reserve=off' if args.no_reserve else '')
    cmd = [str(qemu), *(['-L', bios] if bios else []),
           '-machine', 'prospero,memory-backend=ram,titania=uart,hv-unsupported=' + args.hv_unsupported,
           '-object', backend, '-smp', args.smp, '-nodefaults', '-display', args.display, '-no-user-config',
           '-chardev', 'file,id=uart,path=%s' % (run / 'console.log'),
           '-kernel', str(cache / loader['path']),
           '-qmp', 'tcp:127.0.0.1:%d,server=on,wait=on' % qmp_port,
           '-no-reboot', '-action', 'shutdown=pause', '-action', 'panic=pause',
           '-d', args.trace, '-D', str(run / 'qemu.log')]
    for blob in manifest['blobs']:
        cmd += ['-device', 'loader,file=%s,addr=%#x,force-raw=on' % (cache / blob['path'], blob['pa'])]
    if plugin:
        cmd += ['-plugin', '%s,out=%s,milestones=%s,interval=5' % (plugin, run / 'monitor.log', milestones)]
    if args.icount:
        cmd += ['-icount', args.icount]
    if args.system_ex_img:
        cmd += ['-drive', f'if=none,id=salina-usb1,format=raw,readonly=on,file={args.system_ex_img.resolve()}']
    cmd += rom_args + args.qemu_arg
    gdb_port = free_port() if args.breakpoints or args.watchpoints else None
    if gdb_port:
        cmd += ['-gdb', 'tcp:127.0.0.1:%d' % gdb_port]
    if args.checkpoint or args.resume:
        # The run state (e.g. 'debug' at a breakpoint) is not part of a checkpoint.
        cmd += ['-global', 'migration.store-global-state=off']
    if args.resume:
        cmd += ['-incoming', 'defer']
    else:
        cmd += ['-S']
    (run / 'command.json').write_text(json.dumps(dict(argv=cmd, inputs=str(cache), manifest_kernel=manifest['kernel_sha256']), indent=1))
    stderr = open(run / 'stderr.log', 'wb')
    proc = subprocess.Popen(cmd, stdout=stderr, stderr=subprocess.STDOUT)
    started = time.monotonic()
    summary = dict(schema='prospero-run-v1', run=str(run), qemu=str(qemu), inputs=str(cache),
                   laboratory_choices=manifest['laboratory_choices'], stop='running')
    try:
        q = Qmp(qmp_port)
        if args.resume:
            q.cmd('migrate-set-capabilities', capabilities=[{'capability': 'mapped-ram', 'state': True}])
            q.cmd('migrate-incoming', uri='file:' + str(Path(args.resume).resolve()))
            while q.cmd('query-migrate').get('status') not in ('completed', 'failed'):
                time.sleep(0.2)
        rsp = None
        if gdb_port:
            rsp = Rsp(gdb_port)
            for a in args.breakpoints:
                if rsp.packet('Z1,%x,1' % int(a, 16)) != 'OK':
                    raise RuntimeError('breakpoint %s refused' % a)
            for a in args.watchpoints:
                if rsp.packet('Z2,%x,8' % int(a, 16)) != 'OK':
                    raise RuntimeError('watchpoint %s refused' % a)
            rsp.packet('c', wait=False)
        else:
            q.cmd('cont')
        budget = args.budget_mib * (1 << 20)
        peak_rss = 0
        panic_seen = None
        console_match_seen = None
        console_match_pat = None
        stop_patterns = [re.compile(pat.encode('utf-8')) for pat in args.stop_on_console]
        while True:
            if rsp:
                try:
                    stop = rsp.reply(timeout=1.0)
                    m = re.search(r'thread:([0-9a-fA-F]+)', stop)
                    if m:
                        q.cpu_index = int(m.group(1), 16) - 1
                    hits = summary.setdefault('break_hits', [])
                    hit = {c: q.hmp(c)[:4000] for c in args.hmp}
                    for spec in args.follow:
                        expr, _, command = spec.partition(':')
                        reg, sign, off = re.fullmatch(r'(\w+)([+-]?)(\w*)', expr).groups()
                        value = re.search(r'\b%s\s*=\s*([0-9a-f]{16})' % reg.upper(),
                                          q.hmp('info registers'))
                        at = int(value.group(1), 16) + int((sign or '+') + (off or '0'), 16)
                        got = re.search(r':\s*0x([0-9a-f]{16})', q.hmp('x/1gx %#x' % (at & (2**64 - 1))))
                        hit[spec] = (q.hmp(command.replace('{p}', '0x' + got.group(1)))[:6000]
                                     if got else 'pointer unreadable')
                    hits.append(hit)
                    if len(hits) < args.break_hits:
                        try:
                            rsp.packet('s')      # step off the breakpoint first
                        except (socket.timeout, TimeoutError):
                            q.cmd('stop')
                            summary['stop'] = 'debugger-step-timeout'
                            break
                        rsp.packet('c', wait=False)
                        continue
                    summary['stop'] = 'breakpoint:' + stop
                    break
                except (socket.timeout, TimeoutError):
                    pass
            ev = q.poll_events(0.05 if rsp else 1.0)
            # With hardware breakpoints, RSP owns debug-stop handling. A STOP
            # event can reach QMP before the corresponding RSP reply; treating
            # it as a terminal guest stop races the next native breakpoint.
            if rsp and ev and ev['event'] == 'STOP' and not ev.get('data', {}).get('reason'):
                ev = None
            elapsed = time.monotonic() - started
            peak_rss = max(peak_rss, rss_bytes(proc.pid) or 0)
            console_path = run / 'console.log'
            if not args.keep_running_after_panic and console_path.exists():
                text = console_path.read_bytes()[-65536:]
                at = text.find(b'panic:') if b'panic:' in text else text.find(b'Fatal trap')
                if at >= 0 and panic_seen is None:
                    panic_seen = time.monotonic()
                elif panic_seen is not None and time.monotonic() - panic_seen > 1.0:
                    q.cmd('stop')
                    summary['stop'] = 'guest-panic'
                    break
            if stop_patterns and console_path.exists():
                tail = console_path.read_bytes()[-65536:]
                if console_match_seen is None:
                    for pat in stop_patterns:
                        if pat.search(tail):
                            console_match_seen = time.monotonic()
                            console_match_pat = pat.pattern.decode('utf-8', 'replace')
                            break
                elif time.monotonic() - console_match_seen >= args.stop_grace:
                    q.cmd('stop')
                    summary['stop'] = 'console-match:' + (console_match_pat or '')
                    break
            if ev and ev['event'] in ('STOP', 'SHUTDOWN', 'GUEST_PANICKED', 'RESET'):
                status = q.cmd('query-status')
                if ev['event'] == 'RESET' and status.get('running'):
                    continue
                if not status.get('running'):
                    summary['stop'] = 'guest-stopped:%s:%s' % (ev['event'], ev.get('data', {}).get('reason', ''))
                    break
            if proc.poll() is not None:
                summary['stop'] = 'qemu-exited:%d' % proc.returncode
                break
            if elapsed > args.timeout:
                q.cmd('stop')
                summary['stop'] = 'wall-timeout'
                break
            if dir_bytes(run) > budget:
                q.cmd('stop')
                summary['stop'] = 'diagnostic-budget'
                break
            if args.stop_at_milestone and (run / 'monitor.log').exists() and \
                    (' name=%s\n' % args.stop_at_milestone) in (run / 'monitor.log').read_text(errors='replace'):
                q.cmd('stop')
                summary['stop'] = 'milestone:' + args.stop_at_milestone
                break
        summary['wall_seconds'] = round(time.monotonic() - started, 3)
        summary['peak_rss_bytes'] = peak_rss or None
        summary['status'] = q.cmd('query-status')
        summary['registers'] = q.hmp('info registers')
        summary['hmp'] = {}
        summary['hit_memory'] = {}
        observed_monitor = ((run / 'monitor.log').read_text(errors='replace')
                            if args.read_hit_memory else '')
        for request in args.read_hit_memory:
            name, register, count = request.split(':')
            count = int(count)
            if not 1 <= count <= 256 or not re.fullmatch(r'[a-z0-9]+', register):
                raise ValueError('invalid bounded milestone-memory read')
            matches = re.findall(r'^hit name=' + re.escape(name) + r' .*?\b' +
                                 register + r'=(0x[0-9a-f]+)', observed_monitor, re.M)
            if matches:
                address = int(matches[-1], 16)
                summary['hit_memory'][request] = dict(address=hex(address),
                    data=q.hmp('x/%dbx %#x' % (count, address)))
        for i, c in enumerate(args.hmp):
            out = q.hmp(c)
            summary['hmp'][c] = out[:20000]
            if len(out) > 20000:        # full text beside the summary, bounded
                (run / ('hmp-%d.txt' % i)).write_text(out[:4 << 20])
        for text in args.walk:
            va = int(text, 16)
            table = int(re.search(r'CR3=([0-9a-f]+)', summary['registers']).group(1), 16)
            levels = []
            for shift in (39, 30, 21, 12):
                slot = (table & 0x000ffffffffff000) + ((va >> shift) & 0x1ff) * 8
                entry = int(q.hmp('xp/1gx %#x' % slot).split()[1], 16)
                levels.append([hex(slot), hex(entry)])
                if not entry & 1 or (shift in (30, 21) and entry & 0x80):
                    break
                table = entry
            summary.setdefault('walk', {})[hex(va)] = levels
        if args.dump_pid is not None:
            def _rd64(va):
                m = re.search(r':\s*0x([0-9a-f]{16})', q.hmp('x/1gx %#x' % va))
                return int(m.group(1), 16) if m else 0
            def _rdp64(pa):
                m = re.search(r':\s*0x([0-9a-f]{16})', q.hmp('xp/1gx %#x' % pa))
                return int(m.group(1), 16) if m else 0
            def _rdstr(va):
                out = q.hmp('x/4gx %#x' % va)
                bs = b''.join(int(x, 16).to_bytes(8, 'little') for x in re.findall(r'0x([0-9a-f]{16})', out))
                return bs.split(b'\x00', 1)[0].decode('ascii', 'replace')
            def _u2p(cr3, va):
                if not cr3 or va >= 0x0000800000000000:
                    return 0
                tbl = cr3 & 0x000ffffffffff000
                for shift in (39, 30, 21, 12):
                    ent = _rdp64(tbl + ((va >> shift) & 0x1ff) * 8)
                    if not (ent & 1):
                        return 0
                    if shift in (30, 21) and (ent & 0x80):
                        mask = (1 << shift) - 1
                        return (ent & 0x000ffffffffff000 & ~mask) | (va & mask)
                    tbl = ent & 0x000ffffffffff000
                return tbl | (va & 0xfff)
            def _rdu64(cr3, va):
                pa = _u2p(cr3, va)
                return _rdp64(pa) if pa else 0
            p = _rd64(0xffffffff83e45d50)
            found_p = 0
            for _ in range(256):
                if not p or (p >> 48) != 0xffff:
                    break
                pid_word = _rd64(p + 0xb8)
                pid = (pid_word >> 32) & 0xffffffff
                if pid == args.dump_pid:
                    found_p = p
                    break
                p = _rd64(p)
            proc_cr3 = 0
            if found_p:
                vm = _rd64(found_p + 0x200)
                if vm and (vm >> 48) == 0xffff:
                    # 7.00 pmap_activate_sw (0xffffffff80ab4261):
                    # vm_pmap is at vmspace+0x2e8, pm_cr3 is at pmap+0x28 => vmspace+0x310.
                    proc_cr3 = _rd64(vm + 0x310) & 0x000ffffffffff000
            dump = {'proc': hex(found_p), 'cr3': hex(proc_cr3), 'threads': []}
            if found_p:
                td = _rd64(found_p + 0x10)
                for _ in range(128):
                    if not td or (td >> 48) != 0xffff:
                        break
                    qwords = []
                    for off in range(0, 0x500, 0x100):
                        raw = q.hmp('x/32gx %#x' % (td + off))
                        qwords.extend(int(x, 16) for x in re.findall(r'0x([0-9a-f]{16})', raw))
                    tid = (qwords[0x98 // 8] >> 32) & 0xffffffff if len(qwords) > 0x98 // 8 else 0
                    kstrs = {}
                    frame_info = None
                    for idx, val in enumerate(qwords):
                        off = idx * 8
                        if 0xffffffff81000000 <= val < 0xffffffff81800000 and off >= 0x40:
                            s = _rdstr(val)
                            if s and all(32 <= ord(c) < 127 for c in s):
                                kstrs[hex(off)] = s
                        if 0xffffff8000000000 <= val < 0xffffff9000000000 and off >= 0x380 and frame_info is None:
                            if _rd64(val + 0xf0) == 0x43:
                                rip = _rd64(val + 0xe8)
                                rsp = _rd64(val + 0x100)
                                rbp = _rd64(val + 0x40)
                                rdi = _rd64(val + 0x00)
                                bt = [hex(rip)]
                                cur_bp = rbp
                                for _f in range(10):
                                    if not proc_cr3 or cur_bp < 0x10000 or cur_bp >= 0x0000800000000000 or (cur_bp & 7):
                                        break
                                    nxt = _rdu64(proc_cr3, cur_bp)
                                    ret = _rdu64(proc_cr3, cur_bp + 8)
                                    if not ret or ret >= 0x0000800000000000:
                                        break
                                    bt.append(hex(ret))
                                    if nxt <= cur_bp or nxt - cur_bp > 0x100000:
                                        break
                                    cur_bp = nxt
                                umtx_val = None
                                if proc_cr3 and kstrs.get('0x100') in ('umtxn', 'ucond', 'usem') and 0x10000 <= rdi < 0x0000800000000000:
                                    umtx_val = hex(_rdu64(proc_cr3, rdi))
                                frame_info = {
                                    'off': hex(off), 'va': hex(val),
                                    'rip': hex(rip), 'rsp': hex(rsp), 'rbp': hex(rbp),
                                    'rax': hex(_rd64(val + 0x30)),
                                    'rdi': hex(rdi),
                                    'rsi': hex(_rd64(val + 0x08)),
                                    'rdx': hex(_rd64(val + 0x10)),
                                    'bt': bt,
                                    'umtx': umtx_val,
                                }
                    dump['threads'].append({'td': hex(td), 'tid': hex(tid), 'kstrs': kstrs, 'frame': frame_info})
                    td = qwords[2] if len(qwords) > 2 else 0
            summary['pid_dump'] = dump
        for name, prop in (('hv_state', 'state'), ('hv_blocker', 'blocker')):
            summary[name] = q.cmd('qom-get', path='/machine/prospero-hv', property=prop)
        try:
            words = q.hmp('x/2wx %#x' % manifest['dmap_globals']).split()[1:3]
            got = [int(w, 16) for w in words]
            summary['dmap_slot_kernel'] = got
            summary['dmap_slot_consistent'] = got in ([0, 0], manifest['dmap_slot'])
        except (RuntimeError, ValueError, IndexError):
            summary['dmap_slot_kernel'] = None
        try:
            summary['gpu'] = json.loads(q.cmd('qom-get', path='/machine/prospero-gpu', property='access-log'))
        except RuntimeError:
            summary['gpu'] = None
        # Display: sample the DCN scanout (black while no OTG runs).
        try:
            shot = run / 'screen.png'
            q.cmd('screendump', filename=str(shot.resolve()), format='png')
            summary['screen'] = shot.name if shot.exists() else None
        except RuntimeError as exc:
            summary['screen'] = 'screendump failed: %s' % exc
            # Some minimal QEMU builds have no PNG encoder. Preserve the
            # actual PPM output losslessly without retaining 6 MiB of black.
            try:
                ppm = run / 'screen.ppm'
                q.cmd('screendump', filename=str(ppm.resolve()), format='ppm')
                with ppm.open('rb') as src, gzip.open(run / 'screen.ppm.gz', 'wb') as dst:
                    shutil.copyfileobj(src, dst)
                ppm.unlink()
                summary['screen'] = 'screen.ppm.gz'
            except RuntimeError as ppm_exc:
                summary['screen_ppm_error'] = str(ppm_exc)
        if args.probe_phys:
            try:
                _probe = {}
                for _spec in args.probe_phys:
                    _name, _pa, _n = _spec.split(':')
                    _f = run / ('probe_%s.bin' % _name)
                    q.cmd('pmemsave', val=int(_pa, 16), size=int(_n), filename=str(_f.resolve()))
                    _probe[_name] = _f.read_bytes().hex() if _f.exists() else None
                summary['phys_probe'] = _probe
            except (RuntimeError, OSError, ValueError) as _e:
                summary['phys_probe'] = 'err %s' % _e
        try:
            summary['scanout'] = q.cmd('qom-get', path='/machine/prospero-gpu', property='scanout')
        except RuntimeError:
            summary['scanout'] = None
        try:
            # Bounded by the BAR5 register file; one record per touched dword:
            # [byte offset, final stored value, was read, was written].
            touched = json.loads(q.cmd('qom-get', path='/machine/prospero-gpu', property='register-state'))
            (run / 'gpu-registers.json').write_text(json.dumps(touched, separators=(',', ':')))
            summary['gpu_registers'] = dict(path='gpu-registers.json', count=len(touched))
            summary['gpu_commands'] = json.loads(q.cmd('qom-get', path='/machine/prospero-gpu', property='command-state'))
        except RuntimeError:
            summary['gpu_registers'] = None
        summary['titania_tx_bytes'] = q.cmd('qom-get', path='/machine/prospero-titania', property='tx-bytes')
        if args.checkpoint:
            q.cmd('migrate-set-capabilities', capabilities=[{'capability': 'mapped-ram', 'state': True}])
            q.cmd('migrate', uri='file:' + str(Path(args.checkpoint).resolve()))
            for attempt in range(40):
                while q.cmd('query-migrate').get('status') not in ('completed', 'failed'):
                    time.sleep(0.2)
                st = q.cmd('query-migrate')
                # A device may refuse while an operation is in flight (NVMe
                # command, unposted completion): let the guest run briefly.
                if st.get('status') == 'completed' or 'nvme:' not in st.get('error-desc', ''):
                    break
                q.cmd('cont'); time.sleep(0.05); q.cmd('stop')
                q.cmd('migrate', uri='file:' + str(Path(args.checkpoint).resolve()))
            summary['checkpoint'] = dict(path=args.checkpoint, status=st.get('status'),
                                         error=st.get('error-desc'), attempts=attempt + 1)
        q.cmd('quit')
    except (OSError, ConnectionError, RuntimeError) as exc:
        summary['observer_error'] = '%s: %s' % (type(exc).__name__, exc)
        summary['stop'] = 'observer-error'
    finally:
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
        stderr.close()
    summary['qemu_returncode'] = proc.returncode
    mon = (run / 'monitor.log').read_text(errors='replace').splitlines() if (run / 'monitor.log').exists() else []
    summary['milestones'] = [l for l in mon if l.startswith('summary-milestone') and ' hits=0 ' not in l]
    summary['monitor_summary'] = next((l for l in reversed(mon) if l.startswith('summary ')), None)
    console = (run / 'console.log').read_bytes() if (run / 'console.log').exists() else b''
    summary['console_bytes'] = len(console)
    summary['console_tail'] = console[-600:].decode('latin-1')
    first = [l for l in console.decode('latin-1').splitlines() if 'Fatal trap' in l or 'panic:' in l]
    summary['first_fatal_console_lines'] = first[:3]
    summary['run_bytes'] = dir_bytes(run)
    (run / 'summary.json').write_text(json.dumps(summary, indent=1))
    if args.uart_archive and (run / 'console.log').exists():
        archive = Path(args.uart_archive)
        archive.mkdir(parents=True, exist_ok=True)
        tag = dt.datetime.now().strftime('%Y%m%d-%H%M%S') + '-' + run.name
        shutil.copyfile(run / 'console.log', archive / (tag + '-console.log'))
        shutil.copyfile(run / 'summary.json', archive / (tag + '-summary.json'))
        summary['uart_archive'] = str(archive / (tag + '-console.log'))
    print(json.dumps({k: summary[k] for k in ('stop', 'wall_seconds', 'monitor_summary', 'console_bytes', 'hv_blocker',
                                             'first_fatal_console_lines', 'peak_rss_bytes', 'run_bytes')
                      if k in summary}, indent=1))
    for line in summary['milestones']:
        print(line)
    return 1 if summary.get('observer_error') or proc.returncode else 0


if __name__ == '__main__':
    sys.path.insert(0, str(ROOT))
    sys.exit(main())
