"""Executable tests for the Prospero QEMU platform and launcher.

PROSPERO_QEMU=<qemu-system-x86_64> enables tests that execute guests.
PROSPERO_KERNEL=<700_t_manu_kernel.elf> additionally enables kernel tests
(handoff layout always, boot frontier when PROSPERO_BOOT_TEST=1).
"""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from prospero.run import Qmp, free_port  # noqa: E402

QEMU = os.environ.get('PROSPERO_QEMU')
KERNEL = os.environ.get('PROSPERO_KERNEL')


def build_guest(tmp, source='hvtest.S'):
    src = Path(__file__).with_name('guest') / source
    obj, out, elf = tmp / 'hvtest.o', tmp / 'hvtest.bin', tmp / 'hvtest.elf'
    # MinGW's GNU ld only supports PE. Use the existing LLVM ELF tools on
    # Windows; these guests must be ELF/a.out Multiboot, never PE images.
    cc = [shutil.which('clang') or 'clang', '--target=x86_64-elf'] if os.name == 'nt' else ['gcc']
    linker = (shutil.which('ld.lld') or 'ld.lld.exe') if os.name == 'nt' else 'ld'
    subprocess.run([*cc, '-c', '-x', 'assembler-with-cpp', str(src), '-o', str(obj)], check=True)
    for extra, target in ((['--oformat=binary'], out), ([], elf)):
        subprocess.run([linker, *(['--image-base=0'] if os.name == 'nt' else []),
                        '-m', 'elf_x86_64', '-nostdlib', '-Ttext=0x100000', '-e', '_start', *extra,
                        str(obj), '-o', str(target)], check=True)
    return out


class Guest:
    def __init__(self, args, tmp):
        self.port = free_port()
        self.console = tmp / 'console.log'
        self.proc = subprocess.Popen([QEMU, *args, '-qmp', 'tcp:127.0.0.1:%d,server=on,wait=on' % self.port,
                                      '-display', 'none', '-nodefaults', '-no-reboot',
                                      '-action', 'shutdown=pause'],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.q = Qmp(self.port)

    def run_until_stopped(self, timeout=20):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if not self.q.cmd('query-status')['running']:
                return self.q.cmd('query-status')['status']
            self.q.poll_events(0.2)
        return 'running'

    def close(self):
        try:
            self.q.cmd('quit')
        except Exception:
            pass
        self.q.sock.close()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


@unittest.skipUnless(QEMU, 'set PROSPERO_QEMU')
class PlatformTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='prospero-test-'))
        self.guest_bin = build_guest(self.tmp)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_hypervisor_calls_psp_mailbox_and_unknown_contract(self):
        g = Guest(['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(self.guest_bin),
                   '-chardev', 'file,id=uart,path=%s' % (self.tmp / 'console.log')], self.tmp)
        try:
            status = g.run_until_stopped()
            state = json.loads(g.q.cmd('qom-get', path='/machine/prospero-hv', property='state'))
            blocker = g.q.cmd('qom-get', path='/machine/prospero-hv', property='blocker')
            regs = g.q.hmp('info registers')
        finally:
            g.close()
        console = (self.tmp / 'console.log').read_bytes()
        self.assertEqual(console, b'TABCD', console)
        self.assertEqual(status, 'paused')
        self.assertTrue(state['identity_requested'])
        self.assertEqual(state['tmr'], [dict(id=1, base=0x01000000, length=0x10000, committed=True)])
        self.assertIn('PSP mailbox command 0x7f left pending', blocker)
        self.assertIn('unimplemented hypercall selector', blocker)
        self.assertRegex(regs, r'EAX=00000077')   # registers untouched at the stop

    def test_stock_pc_machine_unchanged(self):
        g = Guest(['-M', 'pc', '-m', '256M', '-kernel', str(self.guest_bin),
                   '-chardev', 'file,id=dbg,path=%s' % (self.tmp / 'bios.log'),
                   '-device', 'isa-debugcon,chardev=dbg,iobase=0x402'], self.tmp)
        try:
            status = g.run_until_stopped()
            with self.assertRaises(RuntimeError):
                g.q.cmd('qom-get', path='/machine/prospero-hv', property='state')
            log = g.q.hmp('info registers')
        finally:
            g.close()
        # SeaBIOS ran, then the guest's first VMMCALL raised #UD (no IDT: triple fault).
        self.assertIn(b'SeaBIOS', (self.tmp / 'bios.log').read_bytes())
        self.assertEqual(status, 'shutdown')      # triple fault, held by -action shutdown=pause
        self.assertIn('EAX=0000001f', log)

    def test_single_binary_accepts_legacy_cpu_properties(self):
        g = Guest(['-M', 'pc', '-S', '-cpu', 'EPYC,x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on,'
                   'x-ps5lab-amd-lbr=on,x-ps5lab-sony-msr-experiment=on,x-ps5lab-cpuid-masquerade=on'], self.tmp)
        try:
            cpu = g.q.cmd('query-cpus-fast')[0]['qom-path']
            values = [g.q.cmd('qom-get', path=cpu, property=p) for p in
                      ('x-ps5lab-cpuid-masquerade', 'x-ps5lab-sony-msr-experiment')]
        finally:
            g.close()
        self.assertEqual(values, [True, True])

    def test_prospero_machine_defaults(self):
        g = Guest(['-M', 'prospero', '-m', '256M', '-S'], self.tmp)
        try:
            cpu = g.q.cmd('query-cpus-fast')[0]['qom-path']
            props = {p: g.q.cmd('qom-get', path=cpu, property=p) for p in
                     ('x-ps5lab-strict-msr', 'x-ps5lab-tsc-msr', 'x-ps5lab-sony-msr-experiment', 'type')}
            children = [c['name'] for c in g.q.cmd('qom-list', path='/machine')]
        finally:
            g.close()
        self.assertEqual(props['type'], 'EPYC-x86_64-cpu')
        self.assertTrue(props['x-ps5lab-strict-msr'] and props['x-ps5lab-sony-msr-experiment'])
        for name in ('prospero-hv', 'prospero-psp', 'prospero-titania', 'prospero-mp4'):
            self.assertIn(name, children)

    def test_monitor_image_signature_reports_translated_address(self):
        plugin = next(p for p in (Path(QEMU).parent / 'contrib/plugins').glob('*prospero-mon.*')
                      if p.suffix in ('.dll', '.so'))
        # Authored Multiboot guest: the 32-byte header precedes entry's
        # CLI, MOV ESP, MOV AL, CALL. Signature ends at that CALL's TB end.
        signature = self.guest_bin.read_bytes()[32:45]
        points, log = self.tmp / 'points.txt', self.tmp / 'monitor.log'
        points.write_text('100020 fixed-entry\n'
                          'sig:%s relocated-entry offset=20 log=2\n'
                          'sig:%s wrong-signature offset=20\n' %
                          (signature.hex(), (signature[:-1] + bytes([signature[-1] ^ 1])).hex()))
        g = Guest(['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(self.guest_bin),
                   '-plugin', '%s,out=%s,milestones=%s' % (plugin, log, points),
                   '-chardev', 'file,id=uart,path=%s' % (self.tmp / 'console.log')], self.tmp)
        try:
            self.assertEqual(g.run_until_stopped(), 'paused')
        finally:
            g.close()
        text = log.read_text()
        self.assertIn('addr=0x0000000000100020 base=0x0000000000100000 offset=0x20', text)
        self.assertRegex(text, r'summary-milestone name=relocated-entry .*hits=1 ')
        self.assertRegex(text, r'summary-milestone name=fixed-entry .*hits=1 ')
        self.assertRegex(text, r'summary-milestone name=wrong-signature .*hits=0 ')
        self.assertEqual((self.tmp / 'console.log').read_bytes(), b'TABCD')

    def test_amd_intpend_msr_reads_zero_without_gp(self):
        # 07.00's idle loop (FreeBSD AMD C1E workaround) reads C001_0055;
        # a #GP there killed every vCPU (gen3-acv-14, gen3-full-01).
        binary = build_guest(self.tmp, 'msr_intpend.S')
        g = Guest(['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(binary),
                   '-chardev', f'file,id=uart,path={self.tmp / "console.log"}'], self.tmp)
        try:
            self.assertEqual(g.run_until_stopped(), 'paused')
        finally:
            g.close()
        self.assertEqual((self.tmp / 'console.log').read_bytes(), b'I')

    def test_monitor_memory_values_are_bounded_and_do_not_change_execution(self):
        binary = build_guest(self.tmp, 'monitor_memory.S')
        nm = shutil.which('llvm-nm') or shutil.which('nm')
        result = subprocess.run([nm, '-n', str(binary.with_suffix('.elf'))],
                                check=True, capture_output=True, text=True)
        symbols = {parts[2]: int(parts[0], 16) for line in result.stdout.splitlines()
                   if len(parts := line.split()) == 3}
        points, log = self.tmp / 'points.txt', self.tmp / 'monitor.log'
        points.write_text(''.join(f'{symbols[s]:x} {s} log=2 mem={mode} reg=rax,rcx\n'
                                  for s, mode in (('watch_store', 'write'), ('watch_read', 'read'),
                                                  ('watch_byte', 'rw'), ('no_access', 'rw'))))
        plugin = next(p for p in (Path(QEMU).parent / 'contrib/plugins').glob('*prospero-mon.*')
                      if p.suffix in ('.dll', '.so'))
        g = Guest(['-M', 'prospero,titania=uart', '-m', '256M', '-kernel', str(binary),
                   '-plugin', f'{plugin},out={log},milestones={points}',
                   '-chardev', f'file,id=uart,path={self.tmp / "console.log"}'], self.tmp)
        try:
            self.assertEqual(g.run_until_stopped(), 'paused')
            memory = g.q.hmp('xp/2wx 0x200000')
            self.assertIn('0x11223346', memory)
            self.assertIn('0x000000a5', memory)
            self.assertIn('EAX=00000077', g.q.hmp('info registers'))
        finally:
            g.close()
        text = log.read_text()
        stores = [line for line in text.splitlines() if line.startswith('memory name=watch_store ')]
        self.assertRegex(text, r'hit name=watch_store n=1 .*rax=0x0000000011223344 rcx=0x0000000000000003')
        self.assertEqual(len(stores), 2)
        self.assertIn('vaddr=0x0000000000200000 size=4 low=0x0000000011223344', stores[0])
        self.assertIn('low=0x0000000011223345', stores[1])
        self.assertRegex(text, r'memory name=watch_read .*kind=read .*low=0x0000000011223346')
        self.assertRegex(text, r'memory name=watch_byte .*size=1 low=0x00000000000000a5')
        self.assertIn('summary-memory name=watch_store reads=0 writes=3', text)
        self.assertIn('summary-memory name=no_access reads=0 writes=0', text)
        self.assertEqual((self.tmp / 'console.log').read_bytes(), b'M')


@unittest.skipUnless(KERNEL and Path(KERNEL).is_file(), 'set PROSPERO_KERNEL')
class HandoffTests(unittest.TestCase):
    def test_layout_follows_kernbase_relationship(self):
        from prospero.boot import handoff
        with tempfile.TemporaryDirectory() as tmp:
            m = handoff.generate(KERNEL, ROOT / 'prospero/boot/profiles/pc-i440fx-16g.json', tmp)
            loader = handoff.build_loader(m, tmp)
            self.assertLessEqual(loader['size'], 0x2000)
        self.assertEqual(m['relocations_total'], 67212)
        self.assertEqual(m['relocations_applied'], 49290 + 2952)
        self.assertEqual(m['relocations_outside_image'], 14970)
        segs = [b for b in m['blobs'] if b['role'].startswith('PT_LOAD')]
        self.assertEqual([b['pa'] for b in segs], [0x210000, 0xe60000, 0xe70000, 0x1938000])
        self.assertEqual(m['environment_pa'], 0x46da000)          # page after the image end
        self.assertEqual(m['kernend_pa'], m['module_pa'] + 0x1000)
        self.assertEqual(m['loader_defines']['DMAP_PML4'], 0x15f)
        starts = [int(d['start'], 16) for d in m['efi_descriptors']]
        ends = [int(d['end'], 16) for d in m['efi_descriptors']]
        self.assertEqual(starts, sorted(starts))
        self.assertTrue(all(e <= s for e, s in zip(ends, starts[1:])))


@unittest.skipUnless(QEMU and KERNEL and os.environ.get('PROSPERO_BOOT_TEST'), 'set PROSPERO_BOOT_TEST=1')
class KernelBootTests(unittest.TestCase):
    def test_previous_frontier_is_passed_autonomously(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'run'
            subprocess.run([sys.executable, '-m', 'prospero.run', '--qemu', QEMU, '--kernel', KERNEL,
                            '--cache', str(Path(tmp) / 'cache'), '--out', str(out), '--timeout', '8'],
                           cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
            summary = json.loads((out / 'summary.json').read_text())
            console = (out / 'console.log').read_bytes()
        hits = {m.group(1): int(m.group(2)) for m in
                (re.search(r'name=(\S+) .*hits=(\d+)', l) for l in summary['milestones']) if m}
        self.assertIn(b'Kernel Build ID = 2e32fc7f88d38426', console)
        self.assertEqual(hits.get('native-cr3-switch'), 1)
        self.assertEqual(hits.get('sysinit-entry'), 1)
        self.assertGreater(hits.get('sysinit-callback-return', 0), 48)
        self.assertTrue(summary['dmap_slot_consistent'])
        state = json.loads(summary['hv_state'])
        # This checks passage of the previous frontier. Later native boot
        # legitimately commits additional TMRs (currently also id 10).
        self.assertTrue({1, 6}.issubset({t['id'] for t in state['tmr'] if t['committed']}))


    @unittest.skipIf(os.name == 'nt',
                     'QIOChannelFile nonblocking migration is unsupported on Windows; TCP v4 tested separately')
    def test_checkpoint_at_sysinit_entry_resumes_to_same_frontier(self):
        def run(tmp, name, *extra):
            out = Path(tmp) / name
            subprocess.run([sys.executable, '-m', 'prospero.run', '--qemu', QEMU, '--kernel', KERNEL,
                            '--cache', str(Path(tmp) / 'cache'), '--out', str(out), '--timeout', '15', *extra],
                           cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
            return json.loads((out / 'summary.json').read_text())
        with tempfile.TemporaryDirectory() as tmp:
            ck = Path(tmp) / 'sysinit.ckpt'
            first = run(tmp, 'a', '--break', 'ffffffff8074c060', '--checkpoint', str(ck))
            second = run(tmp, 'b', '--resume', str(ck))
            on_disk = os.stat(ck).st_blocks * 512 if hasattr(os.stat(ck), 'st_blocks') else None
        self.assertEqual(first['checkpoint']['status'], 'completed')
        self.assertRegex(first['registers'], r'RIP=ffffffff8074c060')
        names = ' '.join(second['milestones'])
        self.assertIn('name=sysinit-callback-call', names)
        # Frontier: native gc attach and gbase locks, then the sbl driver
        # waits for PSP SBL firmware (recorded as a blocker).
        self.assertIn('name=gc-pci-attach', names)
        self.assertIn('name=gbase-lock-init', names)
        self.assertIn('PSP SBL mailbox message id 2', second['hv_blocker'])
        if on_disk is not None:
            self.assertLess(on_disk, 256 << 20)      # sparse mapped-ram file


if __name__ == '__main__':
    unittest.main()
