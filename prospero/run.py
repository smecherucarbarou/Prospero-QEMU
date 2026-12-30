# SPDX-License-Identifier: MIT
"""Standalone Prospero boot launcher.

    python -m prospero.run --qemu BUILD/qemu-system-x86_64 [options]

QEMU executes the guest continuously.  The launcher only prepares the
initial memory image (once, cached by content), starts QEMU, observes it
through QMP and the prospero-mon plugin, and writes a bounded summary.
It never changes guest registers or memory after start.
"""
import argparse
from collections import deque
from contextlib import ExitStack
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
sys.path.insert(0, str(ROOT))
from prospero import paths  # noqa: E402

DEFAULT_KERNEL = paths.KERNEL
SHOT_RING = 30          # periodic screenshots retained (ring buffer)
DEFAULT_PROFILE = ROOT / 'prospero/boot/profiles/pc-i440fx-16g.json'
DEFAULT_MILESTONES = ROOT / 'prospero/boot/milestones-0700.txt'


# The emulator is built with the MSYS2 UCRT64 toolchain and links its runtime
# (libwinpthread-1.dll, libgcc_s_seh-1.dll, glib, ...) dynamically.  Windows
# resolves those through PATH, so the calling shell decided which copy was
# loaded: from Git Bash, Git's mingw64 libwinpthread was found first, and its
# pthread_getspecific (behind every emulated-TLS access in TCG) contended on a
# lock, cutting guest throughput about ten-fold (handoff-13, perf-ab A0/C0).
# The child now gets the build toolchain's runtime directory first in PATH.
DEFAULT_RUNTIME_DIR = Path(os.environ.get('PROSPERO_RUNTIME_DIR', r'C:\msys64\ucrt64\bin'))
RUNTIME_DLLS = ('libwinpthread-1.dll', 'libgcc_s_seh-1.dll', 'libglib-2.0-0.dll')


def runtime_environment(qemu, env, runtime_dir=None):
    """Return (child environment, receipt) with the toolchain runtime first in PATH."""
    runtime_dir = Path(runtime_dir or DEFAULT_RUNTIME_DIR)
    child = dict(env)
    if os.name != 'nt' or not runtime_dir.is_dir():
        return child, dict(runtime_dir=str(runtime_dir), applied=False)
    path_key = next((k for k in child if k.upper() == 'PATH'), 'PATH')
    rest = [p for p in child.get(path_key, '').split(os.pathsep) if p]
    first = [str(Path(qemu).resolve().parent), str(runtime_dir)]
    norm = {os.path.normcase(os.path.normpath(p)) for p in first}
    child[path_key] = os.pathsep.join(first + [p for p in rest
                                               if os.path.normcase(os.path.normpath(p)) not in norm])
    return child, dict(runtime_dir=str(runtime_dir), applied=True)


def loaded_modules(pid):
    """Full paths of the DLLs a running Windows process has loaded (read-only)."""
    if os.name != 'nt':
        return []
    import ctypes as c
    import ctypes.wintypes as w
    k32, psapi = c.WinDLL('kernel32'), c.WinDLL('psapi')
    k32.OpenProcess.restype = w.HANDLE
    hp = k32.OpenProcess(0x410, False, pid)
    if not hp:
        return []
    try:
        arr = (c.c_void_p * 1024)()
        need = w.DWORD()
        if not psapi.EnumProcessModulesEx(w.HANDLE(hp), arr, c.sizeof(arr), c.byref(need), 3):
            return []
        out = []
        for i in range(min(need.value // c.sizeof(c.c_void_p), 1024)):
            name = c.create_unicode_buffer(520)
            psapi.GetModuleFileNameExW(w.HANDLE(hp), c.c_void_p(arr[i]), name, 520)
            out.append(name.value)
        return out
    finally:
        k32.CloseHandle(w.HANDLE(hp))


def runtime_receipt(pid, runtime_dir, attempts=50):
    """Which copy of each toolchain runtime DLL the emulator actually loaded."""
    found = {}
    for _ in range(attempts):
        mods = loaded_modules(pid)
        found = {Path(m).name.lower(): m for m in mods if Path(m).name.lower() in RUNTIME_DLLS}
        if 'libwinpthread-1.dll' in found:
            break
        time.sleep(0.1)
    rd = os.path.normcase(os.path.normpath(str(runtime_dir)))
    foreign = {k: v for k, v in found.items()
               if os.path.normcase(os.path.dirname(v)) != rd}
    return dict(runtime_dlls=found, foreign_runtime_dlls=foreign)


def gpu_trace_receipt(qemu, env):
    """Record only graphics settings, with the binary hash at launch."""
    if not any(env.get(k) == '1' for k in ('PROSPERO_GPU_TRACE_NESTED_IB',
                                           'PROSPERO_GPU_TRACE_PM4')):
        return {}
    with open(qemu, 'rb') as exe:
        digest = hashlib.file_digest(exe, 'sha256').hexdigest()
    keys = ('PROSPERO_GPU_TRACE_NESTED_IB', 'PROSPERO_GPU_TRACE_PM4',
            'PROSPERO_GPU_BACKEND', 'PROSPERO_GPU_THREAD', 'PROSPERO_VK_DRAW')
    return dict(qemu_sha256=digest, graphics_environment={k: env[k] for k in keys if k in env})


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
        self.events = deque(maxlen=64)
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
                self.events.append(msg)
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
            self.events.append(msg)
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
    from prospero.savestate import file_hash
    kernel = Path(args.kernel)
    key = hashlib.sha256()
    for path in (kernel, args.profile, ROOT / 'prospero/boot/handoff.py',
                 ROOT / 'prospero/boot/loader.S'):
        key.update(bytes.fromhex(file_hash(path)))
    for part in (str(args.mpbs_selector).encode(), '|'.join(args.boot_info).encode()):
        key.update(hashlib.sha256(part).digest())
    gpu_rom = handoff.gpu_rom_input(json.loads(Path(args.profile).read_text()),args.profile)
    if gpu_rom is not None:
        key.update(hashlib.sha256(gpu_rom[0]).digest())
    if args.kenv:
        key.update(hashlib.sha256(('|'.join(args.kenv)).encode()).digest())
    cache = Path(args.cache) / key.hexdigest()[:16]
    manifest_path = cache / 'manifest.json'
    if not args.allow_unsupported and manifest_path.exists():
        cached = json.loads(manifest_path.read_text())
        if cached['kernel_sha256'] != handoff.SUPPORTED_KERNEL_SHA256:
            raise ValueError('cached kernel requires --allow-unsupported')
    if not (manifest_path.exists() and (cache / 'loader.json').exists()):
        tmp = cache.with_name(cache.name + '.tmp')
        shutil.rmtree(tmp, ignore_errors=True)
        manifest = handoff.generate(kernel, args.profile, tmp, mpbs_selector=args.mpbs_selector,
                                    allow_unsupported=args.allow_unsupported)
        loader = handoff.build_loader(manifest, tmp, cc=args.cc, ld=args.ld)
        if args.boot_info:
            bp = tmp / 'boot-page.bin'; data = bytearray(bp.read_bytes())
            for spec in args.boot_info:
                off_s, hx = spec.split('='); off = int(off_s, 16); b = bytes.fromhex(hx)
                data[off:off + len(b)] = b
            bp.write_bytes(data)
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
    # Screenshots are large and bounded separately; they must not trip the
    # diagnostic budget and stop a run.
    total = 0
    for root, dirs, names in os.walk(path):
        if 'screens' in dirs:
            dirs.remove('screens')
        for name in names:
            total += (Path(root) / name).stat().st_size
    return total


def windows_performance(pid):
    """Query working set, private commit, and accumulated process CPU time."""
    import ctypes as c
    from ctypes import wintypes as w

    class Counters(c.Structure):
        _fields_ = [('size', w.DWORD), ('faults', w.DWORD)] + [
            (name, c.c_size_t) for name in (
                'peak_rss', 'rss', 'peak_pool_paged', 'pool_paged',
                'peak_pool_nonpaged', 'pool_nonpaged', 'pagefile',
                'peak_pagefile', 'private_commit')]

    kernel = c.WinDLL('kernel32', use_last_error=True)
    kernel.OpenProcess.argtypes = [w.DWORD, w.BOOL, w.DWORD]
    kernel.OpenProcess.restype = w.HANDLE
    kernel.CloseHandle.argtypes = [w.HANDLE]
    kernel.K32GetProcessMemoryInfo.argtypes = [w.HANDLE, c.POINTER(Counters), w.DWORD]
    kernel.GetProcessTimes.argtypes = [w.HANDLE] + [c.POINTER(w.FILETIME)] * 4
    sample = {}
    handle = kernel.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return sample
    try:
        counters = Counters()
        counters.size = c.sizeof(counters)
        if kernel.K32GetProcessMemoryInfo(handle, c.byref(counters), counters.size):
            sample.update(rss_bytes=counters.rss, peak_rss_bytes=counters.peak_rss,
                          private_commit_bytes=counters.private_commit)
        times = [w.FILETIME() for _ in range(4)]
        if kernel.GetProcessTimes(handle, *(c.byref(t) for t in times)):
            sample['cpu_seconds'] = sum((t.dwHighDateTime << 32) | t.dwLowDateTime
                                        for t in times[2:]) / 10_000_000
    finally:
        kernel.CloseHandle(handle)
    return sample


def performance_sample(pid, elapsed, rss):
    sample = dict(wall_seconds=round(elapsed, 3))
    if os.name == 'nt':
        sample.update(windows_performance(pid))
    elif rss is not None:
        sample['rss_bytes'] = rss
        try:
            fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
            sample['cpu_seconds'] = (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
        except (OSError, ValueError, IndexError):
            pass
    return sample


def tail_bytes(path, limit):
    with path.open('rb') as source:
        source.seek(max(0, os.fstat(source.fileno()).st_size - limit))
        return source.read(limit)


class MilestoneTail:
    def __init__(self, path, name, hits=False):
        self.path = path
        self.hits = hits      # also accept signature-probe 'hit name=NAME ...' lines
        self.suffix = b' name=' + name.encode('utf-8')
        self.offset = 0

    def found(self):
        try:
            with self.path.open('rb') as source:
                source.seek(self.offset)
                while line := source.readline():
                    if not line.endswith(b'\n'):
                        break
                    self.offset = source.tell()
                    if line.startswith(b'milestone ') and line.rstrip(b'\r\n').endswith(self.suffix):
                        return True
                    if self.hits and line.startswith(b'hit' + self.suffix + b' '):
                        return True
        except FileNotFoundError:
            pass
        return False


def checkpoint_config(args, bios, cache, manifest, loader, rom_args):
    from prospero.savestate import file_hash

    if not bios or not Path(bios).is_dir():
        raise ValueError('managed checkpoints require a QEMU --bios-dir')
    files = sorted(Path(bios).iterdir())
    firmware = {f.name: file_hash(f) for f in files
                if f.is_file() and f.suffix.lower() in ('.bin', '.rom', '.fd')}
    if not firmware:
        raise ValueError('checkpoint firmware directory has no BIOS images')
    # Managed drives own block state. Restrict additional arguments to the
    # modeled device properties that are recorded in the machine contract.
    for i, arg in enumerate(args.qemu_arg):
        if (arg == '-global' and i + 1 < len(args.qemu_arg) and
                args.qemu_arg[i + 1].startswith('prospero-') or
                arg.startswith('-global=prospero-') or
                i > 0 and args.qemu_arg[i - 1] == '-global' and arg.startswith('prospero-')):
            continue
        raise ValueError(f'unsupported managed checkpoint --qemu-arg {arg!r}; '
                         'declare file drives with --checkpoint-media or --checkpoint-disk')
    semantics = {key: os.getenv(key) for key in ('PROSPERO_AUTHMGR_HLE',
                 'PROSPERO_GPU_BACKEND', 'PROSPERO_GPU_THREAD',
                 'PROSPERO_VK_DRAW', 'PROSPERO_CLOCK_DILATION')}
    for key in ('PROSPERO_EXPERIMENTAL_OMSC_AUTH_IMAGE',
                'PROSPERO_EXPERIMENTAL_SYSCORE_AUTH_IMAGE',
                'PROSPERO_EXPERIMENTAL_SHELLCORE_AUTH_IMAGE',
                'PROSPERO_EXPERIMENTAL_SHELLUI_AUTH_IMAGE',
                'PROSPERO_DYNLIBDATA_FILE'):
        path = os.getenv(key)
        if path:
            semantics[key] = file_hash(path)
    if directory := os.getenv('PROSPERO_DYNLIBDATA_DIR'):
        semantics['PROSPERO_DYNLIBDATA_DIR'] = {
            f.name: file_hash(f) for f in sorted(Path(directory).iterdir())
            if f.is_file() and re.fullmatch(r'[0-9a-f]+\.bin', f.name)}
    return dict(machine='prospero', ram_bytes=manifest['ram_bytes'],
                smp=args.smp, icount=args.icount, tcg_thread=args.tcg_thread,
                tb_size=args.tb_size, hv_unsupported=args.hv_unsupported,
                kernel=manifest['kernel_sha256'], loader=file_hash(cache / loader['path']),
                blobs=[dict(pa=b['pa'], sha256=file_hash(cache / b['path']))
                       for b in manifest['blobs']],
                firmware=firmware, globals=rom_args + args.qemu_arg,
                device_environment=semantics)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--qemu', required=True)
    p.add_argument('--plugin', help='prospero-mon plugin (default: next to QEMU build)')
    p.add_argument('--bios-dir', help='QEMU firmware directory (-L)')
    p.add_argument('--kernel', default=str(DEFAULT_KERNEL))
    p.add_argument('--profile', default=str(DEFAULT_PROFILE))
    p.add_argument('--milestones', default=str(DEFAULT_MILESTONES))
    p.add_argument('--cache', default=str(ROOT / 'build/prospero-boot'))
    p.add_argument('--out', help='run directory (default runs/prospero-<time>)')
    p.add_argument('--timeout', type=float, default=600,
                   help='wall-clock limit in seconds, counted after loading a resume checkpoint')
    p.add_argument('--budget-mib', type=float, default=100, help='diagnostic output budget per run')
    p.add_argument('--mpbs-selector', type=lambda v: int(v, 0), default=0x20)
    p.add_argument('--authmgr-hle', action='store_true',
                   help='EXPERIMENTAL opt-in HLE AuthMgr backend for authorized plaintext test executables (no fabricated crypto)')
    p.add_argument('--experimental-omsc-auth', type=Path,
                   help='SIMULATED authorization for the compiled-in SHA-256-pinned OMSC build only')
    p.add_argument('--experimental-syscore-auth', type=Path,
                   help='SIMULATED authid 0x4800000000000007 for the SHA-256-pinned recovered SceSysCore only (no crypto); requires --authmgr-hle')
    p.add_argument('--experimental-shellcore-auth', type=Path,
                   help='SIMULATED identity 0x4800000000000010 for the SHA-256-pinned recovered /system/vsh/SceShellCore.elf only (no crypto); requires --authmgr-hle')
    p.add_argument('--experimental-shellui-auth', type=Path,
                   help='SIMULATED identity 0x480000000000000f (the ShellUI SELF exinfo authid) for the full-image SHA-256-pinned plaintext /system_ex/app/NPXS40087/eboot.bin only; every loaded block must match the pin (no crypto); requires --authmgr-hle')
    p.add_argument('--system-ex-img', type=Path,
                   help='attach a read-only /system_ex FAT32 image as salina-usb1 (/dev/da2)')
    p.add_argument('--boot-info', action='append', default=[],
                   help='OFF=HEXBYTES overlay into the boot parameter page (experimental manu board-info compat)')
    p.add_argument('--kenv', action='append', default=[],
                   help='KEY=VALUE entry written into the FreeBSD kernel environment page (MODINFOMD_ENVP)')
    p.add_argument('--probe-phys', action='append', default=[],
                   help='NAME:HEXADDR:NBYTES physical-memory probe captured into summary (experimental)')
    p.add_argument('--allow-unsupported', action='store_true',
                   help='permit a derived (non-original) kernel image for native-userland experiments')
    p.add_argument('--hv-unsupported', choices=('stop', 'ud'), default='stop')
    p.add_argument('--icount', help='e.g. shift=0 for deterministic virtual time (slower)')
    p.add_argument('--tcg-thread', choices=('single', 'multi'),
                   help='override the QEMU TCG scheduling mode')
    p.add_argument('--tb-size', type=int, help='TCG translation buffer size in MiB')
    p.add_argument('--performance-interval', type=float, default=0,
                   help='sample QEMU process CPU and memory every N seconds (0 = off)')
    p.add_argument('--no-monitor', action='store_true',
                   help='omit the instruction and milestone monitor for overhead comparisons')
    p.add_argument('--no-reserve', action='store_true', default=platform.system() == 'Linux',
                   help='map guest RAM with MAP_NORESERVE (Linux; default there)')
    p.add_argument('--checkpoint', help='publish a new named checkpoint directory on a safe stop')
    p.add_argument('--resume', help='continue from a managed checkpoint directory')
    p.add_argument('--checkpoint-media', action='append', default=[], metavar='ID=RAW',
                   help='attach a read-only raw drive to a new checkpoint run')
    p.add_argument('--checkpoint-disk', action='append', default=[], metavar='ID=RAW',
                   help='attach a writable overlay backed by an immutable raw drive')
    p.add_argument('--checkpoint-qemu-img', help='local qemu-img executable for writable overlays')
    p.add_argument('--checkpoint-compatibility', type=Path,
                   help='review receipt for this exact source/target binary pair and configuration')
    p.add_argument('--checkpoint-timeout', type=float, default=900,
                   help='wall-clock migration deadline in seconds')
    p.add_argument('--stop-at-milestone', help='pause when this milestone is first logged')
    p.add_argument('--stop-after-milestone', action='append', default=[], metavar='NAME=SECONDS',
                   help='pause SECONDS after NAME is first logged (capture window; --timeout still caps)')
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
    p.add_argument('--uart-archive', default=str(paths.UART_ARCHIVE),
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
    p.add_argument('--screenshot-interval', type=float, default=0.0,
                   help='if > 0, QMP screendump the Prospero scanout to '
                        '<run>/screens every N wall-seconds (0 = off)')
    p.add_argument('--livelock-interval', type=float, default=0.0,
                   help='if > 0, sample all vCPUs (HMP info registers -a, read-only) every N '
                        'wall-seconds and record user-mode spins in <run>/livelock.jsonl')
    p.add_argument('--livelock-samples', type=int, default=6,
                   help='consecutive samples in the same address space and RIP window '
                        'that count as a livelock (default 6)')
    p.add_argument('--screenshot-on-stop', action='store_true',
                   help='take one screendump at final stop (VM already paused)')
    p.add_argument('--screenshot-telemetry', action='store_true',
                   help='record GPU queue counters and scanout before and after each screendump')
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
    p.add_argument('--monitor-maxlines', type=int, default=0, metavar='N',
                   help='prospero-mon hard cap on monitor.log lines (0 = plugin default)')
    p.add_argument('--trace', default='guest_errors,unimp', help='QEMU -d categories (bounded by budget)')
    p.add_argument('--cc', default=os.environ.get('CC') or
                   ((shutil.which('clang') or 'clang.exe') if os.name == 'nt' else 'gcc'))
    p.add_argument('--ld', default=os.environ.get('LD') or
                   ((shutil.which('ld.lld') or 'ld.lld.exe') if os.name == 'nt' else 'ld'))
    args = p.parse_args(argv)
    if (args.tcg_thread == 'multi' and args.icount) or (
            args.tb_size is not None and args.tb_size <= 0):
        p.error('MTTCG requires icount off, and --tb-size must be positive')
    if not 0 < args.checkpoint_timeout < float('inf'):
        p.error('--checkpoint-timeout must be finite and positive')
    if not 0 <= args.performance_interval < float('inf'):
        p.error('--performance-interval must be finite and nonnegative')
    if args.no_monitor and (args.stop_at_milestone or args.read_hit_memory or args.plugin):
        p.error('--no-monitor is incompatible with explicit plugin and milestone observations')
    if (args.checkpoint_disk or args.checkpoint_media) and not args.checkpoint:
        p.error('managed drive declarations require --checkpoint')
    if args.resume and (args.checkpoint_disk or args.checkpoint_media or args.system_ex_img):
        p.error('resume gets its entire storage graph from the checkpoint')
    if args.checkpoint_compatibility and not args.resume:
        p.error('--checkpoint-compatibility requires --resume')
    if args.experimental_omsc_auth:
        if not args.authmgr_hle:
            p.error('--experimental-omsc-auth requires --authmgr-hle')
        if not args.experimental_omsc_auth.is_file():
            p.error('--experimental-omsc-auth image does not exist')
    if args.experimental_syscore_auth:
        if not args.authmgr_hle:
            p.error('--experimental-syscore-auth requires --authmgr-hle')
        if not args.experimental_syscore_auth.is_file():
            p.error('--experimental-syscore-auth image does not exist')
    if args.experimental_shellcore_auth:
        if not args.authmgr_hle:
            p.error('--experimental-shellcore-auth requires --authmgr-hle')
        if not args.experimental_shellcore_auth.is_file():
            p.error('--experimental-shellcore-auth image does not exist')
    if args.experimental_shellui_auth:
        if not args.authmgr_hle:
            p.error('--experimental-shellui-auth requires --authmgr-hle')
        if not args.experimental_shellui_auth.is_file():
            p.error('--experimental-shellui-auth image does not exist')
    if args.system_ex_img and not args.system_ex_img.is_file():
        p.error('--system-ex-img image does not exist')

    try:
        return launch(args)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        p.exit(1, f'{error}\n')


def launch(args):
    from prospero import savestate

    qemu = Path(args.qemu).resolve()
    plugin = Path(args.plugin) if args.plugin else next(
        (x for x in (qemu.parent / 'contrib/plugins').glob('*prospero-mon.*') if x.suffix in ('.so', '.dll')), None)
    if args.no_monitor:
        plugin = None
    bios = args.bios_dir or next(
        (str(path) for path in (qemu.parent / 'pc-bios', qemu.parent / 'qemu-bundle/share')
         if (path / 'bios-256k.bin').is_file()), None)
    if args.stop_at_milestone and plugin is None:
        raise ValueError('--stop-at-milestone requires a Prospero monitor plugin')
    incoming = savestate.load_bundle(args.resume) if args.resume else None
    stamp = dt.datetime.now().strftime('%Y%m%d-%H%M%S')
    run = Path(args.out or ROOT / 'runs' / ('prospero-' + stamp)).resolve()
    run.mkdir(parents=True, exist_ok=False)
    if args.authmgr_hle:
        os.environ['PROSPERO_AUTHMGR_HLE'] = '1'
    os.environ.pop('PROSPERO_EXPERIMENTAL_OMSC_AUTH_IMAGE', None)
    if args.experimental_omsc_auth:
        os.environ['PROSPERO_EXPERIMENTAL_OMSC_AUTH_IMAGE'] = str(args.experimental_omsc_auth.resolve())
    os.environ.pop('PROSPERO_EXPERIMENTAL_SYSCORE_AUTH_IMAGE', None)
    if args.experimental_syscore_auth:
        os.environ['PROSPERO_EXPERIMENTAL_SYSCORE_AUTH_IMAGE'] = str(args.experimental_syscore_auth.resolve())
    os.environ.pop('PROSPERO_EXPERIMENTAL_SHELLCORE_AUTH_IMAGE', None)
    if args.experimental_shellcore_auth:
        os.environ['PROSPERO_EXPERIMENTAL_SHELLCORE_AUTH_IMAGE'] = str(args.experimental_shellcore_auth.resolve())
    os.environ.pop('PROSPERO_EXPERIMENTAL_SHELLUI_AUTH_IMAGE', None)
    if args.experimental_shellui_auth:
        os.environ['PROSPERO_EXPERIMENTAL_SHELLUI_AUTH_IMAGE'] = str(args.experimental_shellui_auth.resolve())
    cache, manifest, loader = prepare_inputs(args)
    rom_args = gpu_rom_arguments(manifest, args.qemu_arg)
    with ExitStack() as resources:
        managed = None
        if args.checkpoint or incoming:
            config = checkpoint_config(args, bios, cache, manifest, loader, rom_args)
            build = dict(sha256=savestate.file_hash(qemu),
                         repository_head=paths.source_revision())
            if incoming:
                savestate.verify_build(incoming[1], config, build, args.checkpoint_compatibility)
                storage = incoming[1]['storage']
            else:
                readonly = list(args.checkpoint_media)
                if args.system_ex_img:
                    readonly.append(f'salina-usb1={args.system_ex_img}')
                storage = savestate.initial_media(readonly, args.checkpoint_disk)
            save = resources.enter_context(savestate.Checkpoint(
                args.checkpoint, run.parent, storage, manifest['ram_bytes']))
            managed = (save, config, build)
        return run_guest(args, qemu, plugin, bios, run, cache, manifest, loader,
                         rom_args, incoming, managed)


def run_guest(args, qemu, plugin, bios, run, cache, manifest, loader,
              rom_args, incoming, managed):
    from prospero import livelock, savestate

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
        plugin_arg = '%s,out=%s,milestones=%s,interval=5' % (plugin, run / 'monitor.log', milestones)
        if args.monitor_maxlines > 0:
            plugin_arg += ',maxlines=%d' % args.monitor_maxlines
        cmd += ['-plugin', plugin_arg]
    if args.icount:
        cmd += ['-icount', args.icount]
    if args.tcg_thread or args.tb_size:
        accel = ['tcg']
        if args.tcg_thread:
            accel.append('thread=' + args.tcg_thread)
        if args.tb_size:
            accel.append(f'tb-size={args.tb_size}')
        cmd += ['-accel', ','.join(accel)]
    if managed:
        save, config, build = managed
        drives, expected, overlays = savestate.overlay_arguments(
            save.storage, save.area, args.checkpoint_qemu_img)
        cmd += drives
    elif args.system_ex_img:
        cmd += ['-drive', f'if=none,id=salina-usb1,format=raw,readonly=on,file={args.system_ex_img.resolve()}']
    cmd += rom_args + args.qemu_arg
    gdb_port = free_port() if args.breakpoints or args.watchpoints else None
    if gdb_port:
        cmd += ['-gdb', 'tcp:127.0.0.1:%d' % gdb_port]
    if args.checkpoint or args.resume:
        # The run state (e.g. 'debug' at a breakpoint) is not part of a checkpoint.
        cmd += ['-global', 'migration.store-global-state=off']
    cmd += ['-S']
    if incoming:
        cmd += ['-incoming', 'defer']
    command = dict(argv=cmd, inputs=str(cache), manifest_kernel=manifest['kernel_sha256'])
    command.update(gpu_trace_receipt(qemu, os.environ))
    (run / 'command.json').write_text(json.dumps(command, indent=1))
    stderr = open(run / 'stderr.log', 'wb')
    child_env, runtime = runtime_environment(qemu, os.environ)
    proc = subprocess.Popen(cmd, stdout=stderr, stderr=subprocess.STDOUT, env=child_env)
    if runtime['applied']:
        runtime.update(runtime_receipt(proc.pid, runtime['runtime_dir']))
        for name, path in runtime['foreign_runtime_dlls'].items():
            print(f'WARNING: emulator loaded {name} from {path}, not the toolchain runtime '
                  f'{runtime["runtime_dir"]}; guest throughput may collapse', flush=True)
    command['host_runtime'] = runtime
    (run / 'command.json').write_text(json.dumps(command, indent=1))
    started = time.monotonic()
    execution_budget_started = started
    summary = dict(schema='prospero-run-v1', run=str(run), qemu=str(qemu), pid=proc.pid, inputs=str(cache),
                   laboratory_choices=manifest['laboratory_choices'], stop='running')
    checkpoint_stream = None
    telemetry = None
    has_virtual_clock = False
    peak_rss = 0
    q = None

    def record_performance(phase, elapsed, rss):
        nonlocal peak_rss
        sample = performance_sample(proc.pid, elapsed, rss)
        if has_virtual_clock:
            sample['virtual_clock_ns'] = q.cmd('qom-get', path='/machine', property='virtual-clock-ns')
        telemetry.write(json.dumps(dict(phase=phase, **sample)) + '\n')
        telemetry.flush()
        peak_rss = max(peak_rss, sample.get('peak_rss_bytes', 0), sample.get('rss_bytes', 0))

    try:
        if args.performance_interval:
            telemetry = (run / 'performance.jsonl').open('x', encoding='utf-8')
        q = Qmp(qmp_port)
        if telemetry:
            has_virtual_clock = any(prop['name'] == 'virtual-clock-ns'
                                    for prop in q.cmd('qom-list', path='/machine'))
        if managed:
            savestate.verify_block_graph(q, expected)
            build['qemu_version'] = q.cmd('query-version')
        if incoming:
            if build['qemu_version']['qemu'] != incoming[1]['build']['qemu_version']['qemu']:
                raise ValueError('destination QEMU version differs from the stream producer')
            t0 = time.monotonic()
            savestate.restore_stream(q, incoming[0], incoming[1]['stream'], args.checkpoint_timeout)
            savestate.validate_media(save.storage)
            summary['restore'] = dict(path=str(incoming[0]), status='completed',
                                      seconds=round(time.monotonic() - t0, 3))
            if telemetry:
                record_performance('restored', time.monotonic() - started, rss_bytes(proc.pid))
            execution_budget_started = time.monotonic()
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
        next_sample = 0.0
        panic_seen = None
        screens_dir = run / 'screens'
        last_shot = 0.0
        shot_seq = 0

        def display_state():
            path = '/machine/prospero-gpu'
            state = dict(wall_seconds=round(time.monotonic() - started, 3))
            try:
                state['scanout'] = q.cmd('qom-get', path=path, property='scanout')
                state['gpu_commands'] = json.loads(q.cmd('qom-get', path=path, property='command-state'))
            except (OSError, RuntimeError, ValueError) as exc:
                state['error'] = str(exc)
            return state

        def screendump(tag, keep=False):
            """Write the current scanout to <run>/screens as PPM (QMP owns the
            console; read-only w.r.t. guest). Never let a failure stop the run.
            Periodic (keep=False) shots are pruned to the most recent
            SHOT_RING so disk stays bounded; keep=True shots are never pruned."""
            nonlocal shot_seq
            try:
                screens_dir.mkdir(parents=True, exist_ok=True)
                prefix = 'keep' if keep else 'shot'
                path = screens_dir / ('%s-%04d-%s.ppm' % (prefix, shot_seq, tag))
                before = display_state() if args.screenshot_telemetry else None
                q.cmd('screendump', filename=str(path))
                shot_seq += 1
                if args.screenshot_telemetry:
                    sidecar = dict(screenshot=path.name, before=before, after=display_state())
                    path.with_suffix('.json').write_text(json.dumps(sidecar, indent=2) + '\n',
                                                        encoding='utf-8')
                if not keep:
                    periodic = sorted(screens_dir.glob('shot-*.ppm'))
                    for stale in periodic[:-SHOT_RING]:
                        stale.unlink(missing_ok=True)
                        if args.screenshot_telemetry:
                            stale.with_suffix('.json').unlink(missing_ok=True)
                return path
            except Exception as exc:                       # noqa: BLE001
                summary.setdefault('screenshot_errors', []).append(str(exc))
                return None
        console_match_seen = None
        console_match_pat = None
        milestone_tail = (MilestoneTail(run / 'monitor.log', args.stop_at_milestone)
                          if args.stop_at_milestone else None)
        stop_patterns = [re.compile(pat.encode('utf-8')) for pat in args.stop_on_console]
        livelock_watch = (livelock.LivelockWatch(samples=args.livelock_samples)
                          if args.livelock_interval > 0 else None)
        next_livelock = 0.0
        grace_tails = []
        for spec in args.stop_after_milestone:
            name, _, seconds = spec.rpartition('=')
            grace_tails.append([name, float(seconds), MilestoneTail(run / 'monitor.log', name, hits=True), None])
        while True:
            if rsp:
                try:
                    stop = rsp.reply(timeout=1.0)
                    m = re.search(r'thread:([0-9a-fA-F]+)', stop)
                    if m:
                        q.cpu_index = int(m.group(1), 16) - 1
                    if not stop.startswith(('T05', 'S05')):
                        summary['stop'] = 'debugger-stop:' + stop
                        break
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
            rss = rss_bytes(proc.pid)
            peak_rss = max(peak_rss, rss or 0)
            if telemetry and elapsed >= next_sample:
                record_performance('running', elapsed, rss)
                next_sample = elapsed + args.performance_interval
            if livelock_watch and elapsed >= next_livelock:
                next_livelock = elapsed + args.livelock_interval
                try:
                    found = livelock_watch.update(
                        livelock.parse_registers(q.hmp('info registers -a')), elapsed)
                except (OSError, RuntimeError, ValueError) as exc:
                    summary.setdefault('livelock_errors', []).append(str(exc))
                    found = []
                for item in found:
                    summary.setdefault('livelocks', []).append(item)
                    with (run / 'livelock.jsonl').open('a', encoding='utf-8') as f:
                        f.write(json.dumps(item) + '\n')
            if args.screenshot_interval > 0 and elapsed - last_shot >= args.screenshot_interval:
                last_shot = elapsed
                screendump('t%d' % int(elapsed))
            console_path = run / 'console.log'
            if not args.keep_running_after_panic and console_path.exists():
                text = tail_bytes(console_path, 65536)
                at = text.find(b'panic:') if b'panic:' in text else text.find(b'Fatal trap')
                if at >= 0 and panic_seen is None:
                    panic_seen = time.monotonic()
                elif panic_seen is not None and time.monotonic() - panic_seen > 1.0:
                    q.cmd('stop')
                    summary['stop'] = 'guest-panic'
                    break
            if stop_patterns and console_path.exists():
                tail = text if not args.keep_running_after_panic else tail_bytes(console_path, 65536)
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
            if time.monotonic() - execution_budget_started > args.timeout:
                q.cmd('stop')
                summary['stop'] = 'wall-timeout'
                break
            if dir_bytes(run) > budget:
                q.cmd('stop')
                summary['stop'] = 'diagnostic-budget'
                break
            grace_stop = None
            for grace in grace_tails:
                if grace[3] is None and grace[2].found():
                    grace[3] = time.monotonic()
                    summary.setdefault('milestone_grace_started', {})[grace[0]] = round(elapsed, 3)
                if grace[3] is not None and time.monotonic() - grace[3] >= grace[1]:
                    grace_stop = grace[0]
            if grace_stop:
                q.cmd('stop')
                summary['stop'] = 'milestone-grace:' + grace_stop
                break
            if milestone_tail and milestone_tail.found():
                q.cmd('stop')
                summary['stop'] = 'milestone:' + args.stop_at_milestone
                break
        if args.screenshot_on_stop or args.screenshot_interval > 0:
            final = screendump('stop', keep=True)
            if final:
                summary['final_screenshot'] = str(final)
        summary['wall_seconds'] = round(time.monotonic() - started, 3)
        if telemetry:
            record_performance('stopped', time.monotonic() - started, rss_bytes(proc.pid))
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
            try:
                if args.stop_at_milestone and summary['stop'] != 'milestone:' + args.stop_at_milestone:
                    raise ValueError('requested checkpoint milestone was not reached')
                if (summary['status']['status'] not in ('paused', 'debug') or
                        not summary['stop'].startswith(('milestone:', 'milestone-grace:', 'breakpoint:', 'wall-timeout', 'console-match:'))):
                    raise ValueError(f"checkpoint refused at {summary['stop']} ({summary['status']['status']})")
                t0 = time.monotonic()
                checkpoint_stream = savestate.save_stream(q, save.area / savestate.STREAM,
                                                          args.checkpoint_timeout)
                summary['checkpoint'] = dict(path=str(save.output), status='staged',
                                             bytes=checkpoint_stream['bytes'],
                                             seconds=round(time.monotonic() - t0, 3))
            except (OSError, RuntimeError, ValueError) as exc:
                summary['checkpoint'] = dict(path=str(save.output), status='failed',
                                             error=f'{type(exc).__name__}: {exc}')
            if telemetry and checkpoint_stream:
                record_performance('saved', time.monotonic() - started, rss_bytes(proc.pid))
        q.cmd('quit')
    except (OSError, ConnectionError, RuntimeError, ValueError) as exc:
        summary['observer_error'] = '%s: %s' % (type(exc).__name__, exc)
        summary['stop'] = 'observer-error'
        if q is not None and proc.poll() is None:
            try:
                q.cmd('quit')
            except (OSError, RuntimeError):
                pass
    finally:
        if telemetry:
            telemetry.close()
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
        stderr.close()
    summary['qemu_returncode'] = proc.returncode
    summary['peak_rss_bytes'] = peak_rss or None
    if checkpoint_stream and not proc.returncode and not summary.get('observer_error'):
        try:
            save.publish(config, build, checkpoint_stream, overlays, summary['stop'])
            summary['checkpoint']['status'] = 'completed'
        except (OSError, ValueError) as exc:
            summary['checkpoint'].update(status='failed', error=f'{type(exc).__name__}: {exc}')
    if args.checkpoint and summary.get('checkpoint', {}).get('status') not in ('completed', 'failed'):
        summary['checkpoint'] = dict(path=str(save.output), status='failed',
                                     error=summary.get('observer_error', f'QEMU exited {proc.returncode}'))
    summary['milestones'] = []
    summary['monitor_summary'] = None
    monitor_path = run / 'monitor.log'
    if monitor_path.is_file():
        with monitor_path.open(encoding='utf-8', errors='replace') as monitor:
            for line in monitor:
                if line.startswith('summary-milestone') and ' hits=0 ' not in line:
                    summary['milestones'].append(line.rstrip('\r\n'))
                elif line.startswith('summary '):
                    summary['monitor_summary'] = line.rstrip('\r\n')
    console_path = run / 'console.log'
    summary['console_bytes'] = console_path.stat().st_size if console_path.is_file() else 0
    summary['console_tail'] = tail_bytes(console_path, 600).decode('latin-1') if summary['console_bytes'] else ''
    summary['first_fatal_console_lines'] = []
    if summary['console_bytes']:
        with console_path.open(encoding='latin-1') as console:
            for line in console:
                if 'Fatal trap' in line or 'panic:' in line:
                    summary['first_fatal_console_lines'].append(line.rstrip('\r\n'))
                    if len(summary['first_fatal_console_lines']) == 3:
                        break
    summary['run_bytes'] = dir_bytes(run)
    (run / 'summary.json').write_text(json.dumps(summary, indent=1))
    if args.uart_archive and (run / 'console.log').exists():
        archive = Path(args.uart_archive)
        archive.mkdir(parents=True, exist_ok=True)
        tag = dt.datetime.now().strftime('%Y%m%d-%H%M%S') + '-' + run.name
        shutil.copyfile(run / 'console.log', archive / (tag + '-console.log'))
        shutil.copyfile(run / 'summary.json', archive / (tag + '-summary.json'))
        summary['uart_archive'] = str(archive / (tag + '-console.log'))
    print(json.dumps({k: summary[k] for k in ('stop', 'checkpoint', 'wall_seconds', 'monitor_summary', 'console_bytes', 'hv_blocker',
                                             'first_fatal_console_lines', 'peak_rss_bytes', 'run_bytes')
                      if k in summary}, indent=1))
    for line in summary['milestones']:
        print(line)
    checkpoint_failed = args.checkpoint and summary['checkpoint']['status'] == 'failed'
    return 1 if summary.get('observer_error') or checkpoint_failed or proc.returncode else 0


if __name__ == '__main__':
    sys.path.insert(0, str(ROOT))
    sys.exit(main())
