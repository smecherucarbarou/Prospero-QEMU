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
        return self.reply() if wait else None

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
    p.add_argument('--uart-archive', default=os.environ.get('PROSPERO_UART_ARCHIVE', str(ROOT / 'runs' / 'uart-logs')),
                   help='every run copies its raw console log here (timestamped)')
    p.add_argument('--watch', dest='watchpoints', action='append', default=[],
                   help='hex guest virtual address: stop on an 8-byte write there '
                        '(gdbstub hardware watchpoint, debugging)')
    p.add_argument('--break-hits', type=int, default=1,
                   help='with --break: record HMP output at each of the first N hits, then stop')
    p.add_argument('--smp', default='1',
                   help='-smp value (the console has 8 cores / 16 threads)')
    p.add_argument('--qemu-arg', action='append', default=[],
                   help='extra QEMU argument (e.g. -global prospero-gpu.device-id=0x13e9)')
    p.add_argument('--hmp', action='append', default=[],
                   help='HMP command run when execution stops (debugging, output kept in summary)')
    p.add_argument('--trace', default='guest_errors,unimp', help='QEMU -d categories (bounded by budget)')
    p.add_argument('--cc', default=os.environ.get('CC', 'gcc'))
    p.add_argument('--ld', default=os.environ.get('LD', 'ld'))
    args = p.parse_args(argv)

    qemu = Path(args.qemu).resolve()
    plugin = Path(args.plugin) if args.plugin else next(
        (x for x in (qemu.parent / 'contrib/plugins').glob('*prospero-mon.*') if x.suffix in ('.so', '.dll')), None)
    bios = args.bios_dir or (str(qemu.parent / 'pc-bios') if (qemu.parent / 'pc-bios').is_dir() else None)
    stamp = dt.datetime.now().strftime('%Y%m%d-%H%M%S')
    run = Path(args.out or ROOT / 'runs' / ('prospero-' + stamp)).resolve()
    run.mkdir(parents=True, exist_ok=False)
    cache, manifest, loader = prepare_inputs(args)

    milestones = run / 'milestones.txt'
    milestones.write_text(Path(args.milestones).read_text() +
                          '%x loader-exception-stop\n%x loader-e820-mismatch\n' %
                          (loader['exception_stop'], loader['e820_mismatch']))
    qmp_port = free_port()
    ram = manifest['ram_bytes']
    backend = 'memory-backend-ram,id=ram,size=%d' % ram + (',reserve=off' if args.no_reserve else '')
    cmd = [str(qemu), *(['-L', bios] if bios else []),
           '-machine', 'prospero,memory-backend=ram,titania=uart,hv-unsupported=' + args.hv_unsupported,
           '-object', backend, '-smp', args.smp, '-nodefaults', '-display', 'none', '-no-user-config',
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
    cmd += args.qemu_arg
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
        while True:
            if rsp:
                try:
                    stop = rsp.reply(timeout=1.0)
                    m = re.search(r'thread:([0-9a-fA-F]+)', stop)
                    if m:
                        q.cpu_index = int(m.group(1), 16) - 1
                    hits = summary.setdefault('break_hits', [])
                    hits.append({c: q.hmp(c)[:4000] for c in ['info registers'][:0] + args.hmp})
                    if len(hits) < args.break_hits:
                        rsp.packet('s')          # step off the breakpoint first
                        rsp.packet('c', wait=False)
                        continue
                    summary['stop'] = 'breakpoint:' + stop
                    break
                except (socket.timeout, TimeoutError):
                    pass
            ev = q.poll_events(0.05 if rsp else 1.0)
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
        for i, c in enumerate(args.hmp):
            out = q.hmp(c)
            summary['hmp'][c] = out[:20000]
            if len(out) > 20000:        # full text beside the summary, bounded
                (run / ('hmp-%d.txt' % i)).write_text(out[:4 << 20])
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
    finally:
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
        stderr.close()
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
    return 0


if __name__ == '__main__':
    sys.path.insert(0, str(ROOT))
    sys.exit(main())
