# SPDX-License-Identifier: MIT
"""qtest regression suite for the Prospero ACV (audio compute) control plane.

Replays the register protocol of the 07.00 kernel's sceAcvHwStartWave
(805edf30, reached from open("/dev/acm") in Audiod) against the GPU's BAR5:
  1. ACV_STATUS (0xc1a0) reports HOST_DMA_READY while the host DMA engine is
     idle, so the driver's first wait (0xc1a0 bit 1) completes.
  2. The host DMA descriptor (0xc199..0xc19c) really copies the source bytes
     into the selected wave's local instruction memory; HOST_DMA_BUSY is
     clear afterwards.
  3. The wave launch command (0xc192) is accepted (WAVE_CMD_PENDING clear),
     recorded with its PC and initial SGPRs, and reported in WAVE_BUSY.
  4. Translation and bounds faults latch HOST_XNACK_ERROR and copy nothing.
  5. The wave interpreter executes a synthetic program with the structure
     of the kernel's ACV program (VGPR/LDS init loops, SMEM 0xe6 host
     interrupt, queue poll loop): the interrupt arrives as an IH vector
     (client 0x1a, source = wave, context = payload) and the poll loop is
     recognised as a spin waiting for the host.
  6. An unimplemented instruction stops the wave with a recorded reason and
     raises no interrupt.

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_acv -v
"""
import json
import os
import struct
import time
import unittest

from prospero.tests import test_gpu_dcn as _dcn

GPU_BAR5 = _dcn.GPU_BAR5

ACV_WAVE_DESC = 0xc180
ACV_WAVE_INIT0 = 0xc182
ACV_WAVE_CMD = 0xc192
ACV_INST_BASE = 0xc193
ACV_INST_LIMIT = 0xc195
ACV_DMA_SRC_LO = 0xc199
ACV_DMA_SRC_HI = 0xc19a
ACV_DMA_SIZE = 0xc19b
ACV_DMA_DST = 0xc19c
ACV_STATUS = 0xc1a0
ACV_WAVE_CNTL = 0xcec0
ACV_VMID = 0xceed
GCVM_CTX_CNTL = 0x2880

HOST_DMA_BUSY = 1 << 0
HOST_DMA_READY = 1 << 1
WAVE_CMD_PENDING = 1 << 6
HOST_XNACK_ERROR = 1 << 9
WAVE_BUSY_MASK = 3 << 21
WAVE_STATUS_MASK = 3 << 23

SRC_PA = 0x01000000


class TestProsperoAcv(unittest.TestCase):
    setUp = _dcn.TestProsperoGpuDcn.setUp
    _cleanup = _dcn.TestProsperoGpuDcn._cleanup
    _cfgr = _dcn.TestProsperoGpuDcn._cfgr
    _cfgw = _dcn.TestProsperoGpuDcn._cfgw
    _init_gpu_pci = _dcn.TestProsperoGpuDcn._init_gpu_pci

    def wr(self, idx, val):
        self.qt.writel(GPU_BAR5 + idx * 4, val)

    def rd(self, idx):
        return self.qt.readl(GPU_BAR5 + idx * 4)

    def _acv_state(self):
        for path in self._gpu_paths():
            try:
                return self.qmp.cmd('qom-get', path=path, property='acv-state')
            except Exception:
                continue
        raise AssertionError('prospero-gpu acv-state not found')

    def _gpu_paths(self):
        if getattr(self, '_gpu_path', None):
            return [self._gpu_path]
        found = []

        def walk(path, depth):
            if depth > 4:
                return
            for p in self.qmp.cmd('qom-list', path=path):
                child = f'{path}/{p["name"]}' if path != '/' else f'/{p["name"]}'
                if p['type'] == 'child<prospero-gpu>':
                    found.append(child)
                elif p['type'].startswith('child<'):
                    walk(child, depth + 1)
        walk('/machine', 0)
        self.assertTrue(found, 'no prospero-gpu in QOM tree')
        self._gpu_path = found[0]
        return found

    def start_wave(self, wave, program, pc, dst, vmid=0, init=None):
        """Register order of sceAcvHwStartWave (805ee2e5..805ee4a3)."""
        self.wr(ACV_WAVE_CNTL + wave, ((wave * 8 + 0x30) & 0x38) + 0x47)
        self.wr(ACV_VMID, vmid)
        self.wr(ACV_WAVE_DESC + wave, 0x48003f00)
        self.wr(ACV_INST_BASE + wave, 0)
        self.wr(ACV_INST_LIMIT + wave, 0xbf80)
        init = init or [0, 0, 0, 0, 0xff000000, 7, 4, 0]
        for i, v in enumerate(init):
            self.wr(ACV_WAVE_INIT0 + i, v)
        self.assertTrue(self.rd(ACV_STATUS) & HOST_DMA_READY,
                        'driver wait #1 (HOST_DMA_READY) would spin forever')
        size = (len(program) + 0x7f) & ~0x7f
        self.wr(ACV_DMA_SRC_LO, SRC_PA & 0xffffffff)
        self.wr(ACV_DMA_SRC_HI, SRC_PA >> 32)
        self.wr(ACV_DMA_SIZE, size)
        self.wr(ACV_DMA_DST, (wave << 26) | (dst & 0x1ffe0))
        st = self.rd(ACV_STATUS)
        self.assertFalse(st & HOST_DMA_BUSY, 'driver wait #2 (HOST_DMA_BUSY)')
        self.wr(ACV_WAVE_CMD, ((pc >> 4) & 0x3ff0) | (wave << 3))
        st = self.rd(ACV_STATUS)
        self.assertFalse(st & WAVE_CMD_PENDING, 'driver wait #3 (WAVE_CMD_PENDING)')
        self.wr(ACV_WAVE_CNTL + wave, ((wave * 8 + 0x30) & 0x38) | 7)
        return st

    def test_1_status_idle_ready(self):
        self.assertEqual(self.rd(ACV_STATUS), HOST_DMA_READY)

    def test_2_wave0_dma_and_launch(self):
        program = bytes((i * 37 + 11) & 0xff for i in range(0x1e0))
        self.qt.write_mem(SRC_PA, program + bytes(0x20))
        st = self.start_wave(0, program, pc=0, dst=0)
        self.assertEqual(st & (HOST_XNACK_ERROR | WAVE_STATUS_MASK), 0)
        self.assertEqual(st & WAVE_BUSY_MASK, 1 << 21, 'resident wave 0 is busy')
        s = json.loads(self._acv_state())
        self.assertEqual(s['dma_ok'], 1)
        self.assertEqual(s['dma_fail'], 0)
        self.assertEqual(s['dma_bytes'], 0x200)
        w = s['waves'][0]
        self.assertTrue(w['launched'])
        self.assertEqual(w['pc'], 0)
        self.assertEqual(w['desc'], 0x48003f00)
        self.assertEqual(w['inst_limit'], 0xbf80)
        self.assertEqual(w['init'], [0, 0, 0, 0, 0xff000000, 7, 4, 0])
        self.assertEqual(bytes.fromhex(w['local']), program[:64])
        self.assertFalse(s['waves'][1]['launched'])

    def test_3_wave1_offset_destination(self):
        program = bytes((i * 13 + 5) & 0xff for i in range(0x100))
        self.qt.write_mem(SRC_PA, program)
        self.start_wave(1, program, pc=0xa800, dst=0xa800)
        s = json.loads(self._acv_state())
        w = s['waves'][1]
        self.assertTrue(w['launched'])
        self.assertEqual(w['pc'], 0xa800)
        self.assertEqual(bytes.fromhex(w['local']), program[:64])
        self.assertEqual(s['last_dst'], (1 << 26) | 0xa800)

    def test_4_translation_fault_latches_xnack(self):
        # VMID 2 with its GCVM context disabled cannot be translated.
        self.wr(GCVM_CTX_CNTL + 2, 0)
        self.wr(ACV_VMID, 2)
        self.wr(ACV_DMA_SRC_LO, 0xf1f8000)
        self.wr(ACV_DMA_SRC_HI, 0x7)
        self.wr(ACV_DMA_SIZE, 0x200)
        self.wr(ACV_DMA_DST, 0)
        st = self.rd(ACV_STATUS)
        self.assertTrue(st & HOST_XNACK_ERROR)
        self.assertFalse(st & HOST_DMA_BUSY)
        s = json.loads(self._acv_state())
        self.assertEqual((s['dma_ok'], s['dma_fail']), (0, 1))

    def test_5_bounds_fault(self):
        self.wr(ACV_VMID, 0)
        self.wr(ACV_DMA_SRC_LO, SRC_PA)
        self.wr(ACV_DMA_SRC_HI, 0)
        self.wr(ACV_DMA_SIZE, 0x200)
        self.wr(ACV_DMA_DST, 0x1ff80)      # 0x1ff80 + 0x200 > 128 KiB
        self.assertTrue(self.rd(ACV_STATUS) & HOST_XNACK_ERROR)
        s = json.loads(self._acv_state())
        self.assertEqual(s['dma_fail'], 1)

    IH_CNTL, IH_BASE, IH_RPTR, IH_WPTR = 0x1120, 0x1121, 0x1123, 0x1124
    IH_PA = 0x02000000

    def setup_ih(self):
        self.qt.write_mem(self.IH_PA, bytes(0x1000))
        self.wr(self.IH_BASE, self.IH_PA >> 8)
        self.wr(self.IH_BASE + 1, 0)
        self.wr(self.IH_RPTR, 0)
        self.wr(self.IH_WPTR, 0)
        self.wr(self.IH_CNTL, (1 << 28) | (10 << 1) | 1)   # physical, 4 KiB

    @staticmethod
    def words(*ws):
        return b''.join(w.to_bytes(4, 'little') for w in ws)

    def test_6_interpreter_init_interrupt_and_spin(self):
        prog = self.words(
            0xbefc0380,                 # 00 s_mov_b32 m0, 0
            0x7e008487,                 # 04 v_movreld_b32 v0, 7
            0x807c817c,                 # 08 s_add_u32 m0, m0, 1
            0xbf0aff7c, 0x00000010,     # 0c s_cmp_lt_u32 m0, 16
            0xbf85fffb,                 # 14 s_cbranch_scc1 0x04
            0xbefc0380,                 # 18 s_mov_b32 m0, 0
            0xdac00000, 0x00000000,     # 1c ds_write_addtid_b32 v0
            0x807cff7c, 0x00000080,     # 24 s_add_u32 m0, m0, 0x80
            0xbf0aff7c, 0x00000200,     # 2c s_cmp_lt_u32 m0, 0x200
            0xbf85fff9,                 # 34 s_cbranch_scc1 0x1c
            0xbe8803ff, 0x80000000,     # 38 s_mov_b32 s8, 0x80000000
            0xf7980000, 0x10000000,     # 40 ACV host interrupt, payload s8
            0xbf060002,                 # 48 s_cmp_eq_u32 s2, s0
            0xbf840002,                 # 4c s_cbranch_scc0 0x58
            0xbf82fffd,                 # 50 s_branch 0x48 (poll)
            0xbf810000,                 # 54 s_endpgm
            0xbe8903ff, 0x04000005,     # 58 s_mov_b32 s9, 0x04000005
            0xf7980000, 0x12000000,     # 60 ACV host interrupt, payload s9
            0x80028102,                 # 68 s_add_u32 s2, s2, 1
            0xbf82fff6,                 # 6c s_branch 0x48
        )
        self.setup_ih()
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'spinning', s)
        self.assertEqual(s['interrupts'], 1)
        self.assertEqual(s['cur_pc'] in (0x48, 0x4c, 0x50), True, s)
        self.assertEqual(self.rd(self.IH_WPTR), 32, 'one IH vector')
        iv = self.qt.read_mem(self.IH_PA, 32)
        w0 = int.from_bytes(iv[0:4], 'little')
        self.assertEqual(w0 & 0xffff, 0x001a, 'client 0x1a, source = wave 0')
        self.assertEqual(int.from_bytes(iv[16:20], 'little'), 0x80000000)
        # A spinning wave stays put: no further vectors without host input.
        self.qt.cmd('clock_step 1000000')
        self.assertEqual(self.rd(self.IH_WPTR), 32)
        self.assertTrue(self.rd(ACV_STATUS) & (1 << 21))

    def test_7_unimplemented_instruction_stops_wave(self):
        prog = self.words(0xbefc0380, 0xffffffff, 0xbf810000)
        self.setup_ih()
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'stopped')
        self.assertIn('unimplemented ACV instruction 0xffffffff at 0x4', s['reason'])
        self.assertEqual(s['interrupts'], 0)
        self.assertEqual(self.rd(self.IH_WPTR), 0)
        self.assertFalse(self.rd(ACV_STATUS) & WAVE_BUSY_MASK)

    def test_pending_wave_migration_keeps_local_code_and_emits_one_interrupt(self):
        program = self.words(
            0xbe8803ff, 0x80000000,     # s_mov_b32 s8, 0x80000000
            0xf7980000, 0x10000000,     # host interrupt with payload s8
            0xbf810000,                 # s_endpgm
        )
        self.setup_ih()
        self.qt.write_mem(SRC_PA, program)
        self.start_wave(0, program, pc=0, dst=0)
        source_clock = self.qt.clock_step(1)
        self.assertEqual(self.rd(self.IH_WPTR), 0)
        # A restore has to use migrated local instruction memory.
        self.qt.write_mem(SRC_PA, bytes(len(program)))
        target = type(self)(self._testMethodName)
        target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
        target.setUp()
        self.addCleanup(target.doCleanups)
        uri = f'tcp:127.0.0.1:{_dcn._free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.qmp.cmd('migrate', uri=uri)
        for endpoint in (self, target):
            deadline = time.monotonic() + 20
            while True:
                status = endpoint.qmp.cmd('query-migrate')
                if status.get('status') in ('completed', 'failed', 'cancelled'):
                    break
                self.assertLess(time.monotonic(), deadline, status)
                time.sleep(0.02)
            self.assertEqual(status['status'], 'completed', status)
        target.qt.cmd(f'clock_set {source_clock}')
        self.assertEqual(target.rd(self.IH_WPTR), 0)
        target.qt.clock_step(1_000_000)
        self.assertEqual(target.rd(self.IH_WPTR), 32)
        iv = target.qt.read_mem(self.IH_PA, 32)
        self.assertEqual(int.from_bytes(iv[16:20], 'little'), 0x80000000)
        target.qt.clock_step(1_000_000)
        self.assertEqual(target.rd(self.IH_WPTR), 32)
        wave = json.loads(target._acv_state())['waves'][0]
        self.assertEqual((wave['state'], wave['interrupts']), ('idle', 1))

    def test_8_kernel_program_reaches_poll_loop(self):
        """Optional: ACV_KERNEL_PROGRAM = the 480-byte program the 07.00 kernel
        embeds at 817abbe0 (extracted locally; not part of the repository)."""
        path = os.environ.get('ACV_KERNEL_PROGRAM')
        if not path or not os.path.isfile(path):
            self.skipTest('ACV_KERNEL_PROGRAM not set')
        with open(path, 'rb') as fh:
            prog = fh.read()
        self.setup_ih()
        self.qt.write_mem(SRC_PA, prog + bytes(0x20))
        # Same placement as StartWave: wave 0 program at local 0xa800.
        self.start_wave(0, prog, pc=0xa800, dst=0xa800)
        self.qt.cmd('clock_step 5000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'spinning', s)
        self.assertEqual(s['interrupts'], 1, s)
        iv = self.qt.read_mem(self.IH_PA, 32)
        self.assertEqual(int.from_bytes(iv[0:4], 'little') & 0xffff, 0x001a)
        self.assertEqual(int.from_bytes(iv[16:20], 'little'), 0x80000000)

    def test_9_kernel_program_runs_published_job(self):
        """Optional (ACV_KERNEL_PROGRAM): the ACM publishes a job by writing a
        u16 queue entry and ringing its doorbell; the wave loads the job area into instruction memory
        with the e0/e2/e4 DMA triple, calls it, stores its completion record
        from v0 with e1/e3/e5 and raises a type-1 interrupt."""
        path = os.environ.get('ACV_KERNEL_PROGRAM')
        if not path or not os.path.isfile(path):
            self.skipTest('ACV_KERNEL_PROGRAM not set')
        with open(path, 'rb') as fh:
            prog = fh.read()
        ap = 0x03000000                      # aperture (VMID 0: physical)
        self.setup_ih()
        self.qt.write_mem(ap, b'\xff' * 0x80 + bytes(0x80))
        self.qt.write_mem(ap + 0x4000, bytes(0x2000))
        # Job area index 0x1000 -> ap + 0x400000: "s_setpc_b64 s[10:11]" (return).
        self.qt.write_mem(ap + 0x400000, self.words(0xbe80200a) + bytes(0x3fc))
        self.qt.write_mem(SRC_PA, prog + bytes(0x20))
        self.wr(ACV_WAVE_CNTL, 0x77)
        self.wr(ACV_VMID, 0)
        self.wr(ACV_WAVE_DESC, 0x48003f00)
        self.wr(ACV_INST_BASE, 0)
        self.wr(ACV_INST_LIMIT, 0xbf80)
        for i, v in enumerate([0, 0, 0, 0, ap, 0, 4, 0]):
            self.wr(ACV_WAVE_INIT0 + i, v)
        self.wr(ACV_DMA_SRC_LO, SRC_PA)
        self.wr(ACV_DMA_SRC_HI, 0)
        self.wr(ACV_DMA_SIZE, (len(prog) + 0x7f) & ~0x7f)
        self.wr(ACV_DMA_DST, 0xa800)
        self.wr(ACV_WAVE_CMD, ((0xa800 >> 4) & 0x3ff0))
        self.qt.cmd('clock_step 5000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual((s['state'], s['interrupts']), ('spinning', 1), s)
        # Publish queue-0 entry 0 (flag | job area 0x1000), then the ACM's
        # doorbell (805ed390): qword wp0 | wp1 << 32 at BAR2 + 0x400.
        self.qt.write_mem(ap, struct.pack('<H', 0x9000))
        self.qt.writeq(_dcn.GPU_BAR2 + 0x400, 1)
        self.qt.cmd('clock_step 5000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['interrupts'], 2, s)
        self.assertEqual(s['sgpr'][0], 1, 'queue write pointer advanced')
        self.assertEqual(s['sgpr'][2], 1, 'wave consumed the entry')
        iv = self.qt.read_mem(self.IH_PA + 32, 32)
        ctx = int.from_bytes(iv[16:20], 'little')
        self.assertEqual((ctx >> 26) & 3, 1, 'completion interrupt type')
        rec = struct.unpack('<8I', self.qt.read_mem(ap + 0x4080, 32))
        self.assertEqual(rec[0:4], (1, 0, 1, 0), 'record lanes 0..3 = s0..s3')

    def test_10_vector_alu_dpp_permlane_and_vgpr_dma(self):
        """Vector path (shared RDNA decoder): mbcnt, cvt, fmac, DPP8,
        v_permlanex16, and the 0xe1/0xe3/0xe5 store from VGPR memory
        (bit 31 target, byte offset 0x80 = v1)."""
        dpp8 = sum((7 - i) << (8 + 3 * i) for i in range(8))
        out_pa = 0x02800000
        prog = self.words(
            0xd7650000, 0x000100c1,         # v_mbcnt_lo_u32_b32 v0, -1, 0
            0x7e0202ff, 0x3fc00000,         # v_mov_b32 v1, 1.5
            0x7e040d00,                     # v_cvt_f32_u32 v2, v0
            0x56020502,                     # v_fmac_f32 v1, v2, v2
            0x7e0602e9, dpp8,               # v_mov_b32 v3, v0 dpp8:[7..0]
            0xbe8803ff, 0x76543210,         # s_mov_b32 s8, sel lo
            0xbe8903ff, 0xfedcba98,         # s_mov_b32 s9, sel hi
            0xd7780004, 0x00241100,         # v_permlanex16_b32 v4, v0, s8, s9
            0xbe8b03ff, 0x80000080,         # s_mov_b32 s11, VGPR memory + 0x80
            0xf7840002, 0xfa000000,         # dma out address = s[4:5]
            0xf78c0000, 0xfa000200,         # dma out length 0x200 (v1..v4)
            0xf7940000, 0x16000000,         # dma out go, source s11
            0xbf810000)                     # s_endpgm
        self.qt.write_mem(out_pa, bytes(0x200))
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0, 0, 0, 0, out_pa, 0, 0, 0])
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        v = struct.unpack('<128I', self.qt.read_mem(out_pa, 0x200))
        v1 = [struct.unpack('<f', struct.pack('<I', x))[0] for x in v[0:32]]
        self.assertEqual(v1, [1.5 + l * l for l in range(32)])
        self.assertEqual(list(v[64:96]), [(l & ~7) + 7 - (l & 7) for l in range(32)])
        self.assertEqual(list(v[96:128]), [l ^ 16 for l in range(32)])

    def test_11_dma_to_lds_and_ds_read(self):
        """Block-DMA target bits 31:30 = 3 is LDS (the ACM job uses
        s_mov s12, -2.0 = 0xc0000000 as the LDS base); ds_read_b32 sees it."""
        pa = 0x02900000
        data = bytes(range(0x80))
        prog = self.words(
            0xd7650000, 0x000100c1,         # v_mbcnt_lo_u32_b32 v0, -1, 0
            0x34000082,                     # v_lshlrev_b32 v0, 2, v0
            0xbe8c03f5,                     # s_mov_b32 s12, -2.0 (0xc0000000)
            0xf7800002, 0xfa000000,         # dma in address = s[4:5]
            0xf7880000, 0xfa000080,         # dma in length 0x80
            0xf7900000, 0x18000100,         # dma in go -> LDS + 0x100
            0xd8d80100, 0x01000000,         # ds_read_b32 v1, v0 offset:0x100
            0xbe8b03ff, 0x80000080,         # s_mov_b32 s11, VGPR memory + 0x80 (v1)
            0xf7840002, 0xfa001000,         # dma out address = s[4:5] + 0x1000
            0xf78c0000, 0xfa000080,         # dma out length 0x80
            0xf7940000, 0x16000000,         # dma out go
            0xbf810000)
        self.qt.write_mem(pa, data + bytes(0x1000))
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0, 0, 0, 0, pa, 0, 0, 0])
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 0x80), data)

    def test_16_dma_address_ignores_bits_above_47(self):
        """GFX10 GPU virtual addresses are 48 bits. The 13.20 ACM hands the
        wave s[4:5] with bit 63 set (run 159: "dma in target 0x800 len 0x400
        va 0x8000000800fffc20" stopped the wave at 0xf0); the block DMA
        address uses bits 47:0 only."""
        pa = 0x02a00000
        data = bytes(range(0x80))
        prog = self.words(
            0xf7800002, 0xfa000000,         # dma in address = s[4:5]
            0xf7880000, 0xfa000080,         # dma in length 0x80
            0xbe8b03ff, 0x80000000,         # s_mov_b32 s11, VGPR memory
            0xf7900000, 0x16000000,         # dma in go -> v0
            0xf7840002, 0xfa001000,         # dma out address = s[4:5] + 0x1000
            0xf78c0000, 0xfa000080,         # dma out length 0x80
            0xf7940000, 0x16000000,         # dma out go <- v0
            0xbf810000)
        self.qt.write_mem(pa, data + bytes(0x1000))
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0,
                        init=[0, 0, 0, 0, pa, 0x80000000, 0, 0])
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 0x80), data)

    def test_17_dma_address_ignores_bits_6_0(self):
        """The 13.20 ACM passes s4 = 0xff000020: bits 6:1 are the imem slot
        (s_bfe_u32 s11, s4, 0x60001; s_lshl 7) and the queue table / status
        (+0x4000) / results (+0x4080) live at s[4:5] & ~0x7f (run 161 dumps).
        Block DMA addresses are 128-byte units; bits 6:0 are not address."""
        pa = 0x02b00000
        data = bytes(range(0x80))
        prog = self.words(
            0xf7800002, 0xfa000000,         # dma in address = s[4:5]
            0xf7880000, 0xfa000080,         # dma in length 0x80
            0xbe8b03ff, 0x80000000,         # s_mov_b32 s11, VGPR memory
            0xf7900000, 0x16000000,         # dma in go -> v0
            0xf7840002, 0xfa001000,         # dma out address = s[4:5] + 0x1000
            0xf78c0000, 0xfa000080,         # dma out length 0x80
            0xf7940000, 0x16000000,         # dma out go <- v0
            0xbf810000)
        self.qt.write_mem(pa, data + bytes(0x1000))
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0, 0, 0, 0, pa | 0x20, 0, 0, 0])
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 0x80), data)

    def test_12_scalar_movrel(self):
        """s_movreld_b32 / s_movrels_b32 / s_movreld_b64 / s_movrels_b64
        (RDNA SOP1 0x30 / 0x2e / 0x31 / 0x2f): the SGPR index is the
        encoded register + M0; an index past the SGPR file stops the wave."""
        prog = self.words(
            0xbefc0382,                 # 00 s_mov_b32 m0, 2
            0xbe8030ff, 0xdeadbeef,     # 04 s_movreld_b32 s0, 0xdeadbeef -> s2
            0xbefc0381,                 # 0c s_mov_b32 m0, 1
            0xbe832e01,                 # 10 s_movrels_b32 s3, s1 -> s3 = s2
            0xbefc0382,                 # 14 s_mov_b32 m0, 2
            0xbe842f00,                 # 18 s_movrels_b64 s[4:5], s[0:1] -> s[2:3]
            0xbefc0386,                 # 1c s_mov_b32 m0, 6
            0xbe8031c1,                 # 20 s_movreld_b64 s[0:1], -1 -> s[6:7]
            0xbf810000)                 # 24 s_endpgm
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0x11, 0x22, 0, 0, 0, 0, 0, 0])
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        self.assertEqual(s['sgpr'], [0x11, 0x22] + [0xdeadbeef] * 4 + [0xffffffff] * 2, s)

        bad = self.words(
            0xbefc03ff, 0x00000064,     # 00 s_mov_b32 m0, 100
            0xbe8a30ff, 0x00000001,     # 08 s_movreld_b32 s10, 1 -> s110
            0xbf810000)
        self.qt.write_mem(SRC_PA, bad)
        self.start_wave(1, bad, pc=0, dst=0)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][1]
        self.assertEqual(s['state'], 'stopped', s)
        self.assertIn('0xbe8a30ff at 0x8', s['reason'])

    def test_14_scalar_pack(self):
        """s_pack_ll/lh/hh_b32_b16 (RDNA SOP2 0x32/0x33/0x34), used by the
        13.20 ACV work loop (0x22c, 0x99880208) to advance a 16-bit queue
        index while keeping the high half; they leave SCC unchanged."""
        prog = self.words(
            0xbe8003ff, 0x11112222,     # s_mov_b32 s0, 0x11112222
            0xbe8103ff, 0x33334444,     # s_mov_b32 s1, 0x33334444
            0xbf068080,                 # s_cmp_eq_u32 0, 0 (scc = 1)
            0x99020100,                 # s_pack_ll_b32_b16 s2, s0, s1
            0x99830100,                 # s_pack_lh_b32_b16 s3, s0, s1
            0x9a040100,                 # s_pack_hh_b32_b16 s4, s0, s1
            0x85058081,                 # s_cselect_b32 s5, 1, 0
            0xbf810000)
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0] * 8)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual(s['state'], 'idle', s)
        self.assertEqual(s['sgpr'], [0x11112222, 0x33334444, 0x44442222, 0x33332222,
                                     0x33331111, 1, 0, 0], s)

    def test_15_doorbell_wakes_self_halted_wave(self):
        """The 13.20 program ends an empty poll with s_sethalt (0x2a8) instead
        of spinning. In run 158 the ACM's doorbell (s0=1) reached the wave
        while it was halted, the batch never ran and the ACM killed Audiod
        ("sceAcmBatch_Wait ... stuck", 0xa1944001). A doorbell resumes a wave
        that halted itself; a host halt (command 1) still needs command 4."""
        prog = self.words(
            0xbe8803ff, 0x80000000,     # 00 s_mov_b32 s8, 0x80000000
            0xf7980000, 0x10000000,     # 08 host interrupt, payload s8
            0xbf060002,                 # 10 s_cmp_eq_u32 s2, s0
            0xbf840002,                 # 14 s_cbranch_scc0 0x20
            0xbf8d0001,                 # 18 s_sethalt 1
            0xbf82fffc,                 # 1c s_branch 0x10
            0xbe8903ff, 0x04000005,     # 20 s_mov_b32 s9, 0x04000005
            0xf7980000, 0x12000000,     # 28 host interrupt, payload s9
            0x80028102,                 # 30 s_add_u32 s2, s2, 1
            0xbf82fff6)                 # 34 s_branch 0x10
        self.setup_ih()
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0] * 8)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual((s['state'], s['interrupts']), ('halted', 1), s)
        self.qt.writeq(_dcn.GPU_BAR2 + 0x400, 1)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual((s['state'], s['interrupts']), ('halted', 2), s)
        self.assertEqual(s['sgpr'][2], 1, 'wave consumed the entry')
        # Host halt: a doorbell must not resume it.
        self.wr(ACV_WAVE_CMD, 1)
        self.qt.writeq(_dcn.GPU_BAR2 + 0x400, 2)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual((s['state'], s['interrupts']), ('halted', 2), s)
        self.wr(ACV_WAVE_CMD, 4)
        self.qt.cmd('clock_step 1000000')
        s = json.loads(self._acv_state())['waves'][0]
        self.assertEqual((s['state'], s['interrupts']), ('halted', 3), s)

    def test_13_kernel_1320_program_start_interrupt(self):
        """Optional (PROSPERO_KERNEL_1320 = local fw/kernel_1320.bin): the
        13.20 ACM's ACV program starts with an SGPR/VGPR/LDS poison prologue
        (s_movreld_b32, v_movreld_b32, ds_write_addtid_b32) before its
        "wave started" host interrupt; run 157 stopped at s_movreld_b32
        (trace: 'unimplemented ACV instruction 0xbe8030ff at 0x8') and
        /dev/acm open never returned. The program is located in the local
        kernel image by its first three dwords; no firmware is stored here."""
        path = os.environ.get('PROSPERO_KERNEL_1320')
        if not path or not os.path.isfile(path):
            self.skipTest('PROSPERO_KERNEL_1320 not set')
        with open(path, 'rb') as fh:
            image = fh.read()
        head = self.words(0xbfa00003, 0xbefc0386, 0xbe8030ff)
        at = image.find(head)
        self.assertGreaterEqual(at, 0, 'ACV program not found in kernel image')
        prog = image[at:at + 0x300]
        ap = 0x03000000
        self.setup_ih()
        self.qt.write_mem(ap, bytes(0x10000))
        self.qt.write_mem(SRC_PA, prog)
        # Placement seen in run 157: launch pc 0, DMA to local+0, 0x300 bytes.
        self.start_wave(0, prog, pc=0, dst=0, init=[0, 0, 0, 0, ap, 0, 4, 0])
        self.qt.cmd('clock_step 20000000')
        s = json.loads(self._acv_state())['waves'][0]
        # Variant 0x180cf30 ends its empty poll with s_sethalt (0x2a8): a halted
        # wave waits for the host resume command; both are waiting states.
        self.assertIn(s['state'], ('spinning', 'halted'), s)
        self.assertEqual(s['interrupts'], 1, s)
        iv = self.qt.read_mem(self.IH_PA, 32)
        self.assertEqual(int.from_bytes(iv[0:4], 'little') & 0xffff, 0x001a)
        self.assertEqual(int.from_bytes(iv[16:20], 'little'), 0x80000000)



class TestProsperoAcvThread(TestProsperoAcv):
    """The same programs on the ACV thread, which ignores the virtual clock."""

    def setUp(self):
        old = os.environ.get('PROSPERO_ACV_THREAD')
        os.environ['PROSPERO_ACV_THREAD'] = '1'
        try:
            super().setUp()
        finally:
            if old is None:
                del os.environ['PROSPERO_ACV_THREAD']
            else:
                os.environ['PROSPERO_ACV_THREAD'] = old
        plain = self.qt.cmd

        def cmd(line, *a, **k):
            r = plain(line, *a, **k)
            if line.startswith('clock_step'):
                time.sleep(0.15)
            return r
        self.qt.cmd = cmd

    def test_pending_wave_migration_keeps_local_code_and_emits_one_interrupt(self):
        """A wave launched while the VM is stopped runs only on the target."""
        program = self.words(0xbe8803ff, 0x80000000, 0xf7980000, 0x10000000,
                             0xbf810000)
        self.setup_ih()
        self.qt.write_mem(SRC_PA, program)
        self.qmp.cmd('stop')
        self.start_wave(0, program, pc=0, dst=0)
        time.sleep(0.15)
        self.assertEqual(self.rd(self.IH_WPTR), 0, 'ran in a stopped VM')
        self.qt.write_mem(SRC_PA, bytes(len(program)))
        target = type(self)(self._testMethodName)
        target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
        target.setUp()
        self.addCleanup(target.doCleanups)
        uri = f'tcp:127.0.0.1:{_dcn._free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.qmp.cmd('migrate', uri=uri)
        for endpoint in (self, target):
            deadline = time.monotonic() + 20
            while True:
                status = endpoint.qmp.cmd('query-migrate')
                if status.get('status') in ('completed', 'failed', 'cancelled'):
                    break
                self.assertLess(time.monotonic(), deadline, status)
                time.sleep(0.02)
            self.assertEqual(status['status'], 'completed', status)
        self.assertEqual(target.rd(self.IH_WPTR), 0)
        target.qmp.cmd('cont')
        time.sleep(0.3)
        self.assertEqual(target.rd(self.IH_WPTR), 32)
        wave = json.loads(target._acv_state())['waves'][0]
        self.assertEqual((wave['state'], wave['interrupts']), ('idle', 1))

    def test_2_wave0_dma_and_launch(self):
        self.skipTest('needs a wave that waits for the virtual clock')

    def test_18_no_doorbell_is_lost(self):
        """Doorbells race the wave going to sleep; each must be served."""
        prog = self.words(
            0xbf060002,                 # 00 s_cmp_eq_u32 s2, s0
            0xbf840002,                 # 04 s_cbranch_scc0 0x10
            0xbf8d0001,                 # 08 s_sethalt 1
            0xbf82fffc,                 # 0c s_branch 0x0
            0x80028102,                 # 10 s_add_u32 s2, s2, 1
            0xbf82fffa)                 # 14 s_branch 0x0
        self.setup_ih()
        self.qt.write_mem(SRC_PA, prog)
        self.start_wave(0, prog, pc=0, dst=0, init=[0] * 8)
        for i in range(1, 1501):
            self.qt.writeq(_dcn.GPU_BAR2 + 0x400, i)
            if i % 50 == 0:
                time.sleep(0.005)
                s = json.loads(self._acv_state())['waves'][0]
                self.assertEqual((s['state'], s['sgpr'][2]), ('halted', i), s)


if __name__ == '__main__':
    unittest.main()
