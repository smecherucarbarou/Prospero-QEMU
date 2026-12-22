# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for the Prospero SBL SysMail transport.

The SBL front end (prospero/qemu/tree/hw/i386/prospero/sbl_hle.c) also owns
the narrow channel-A SysMail configuration subset the kernel issues before and
around AuthMgr traffic.  The AuthMgr per-context suite exercises channel-A
command 6 (secure-module requests); this module exercises the sibling surface
that command 6 depends on but which had no direct qtest:

  * channel A command 2  "connect SBL"  -> doorbell completion, no error bit;
  * channel A command 5  SysMail:
      - service 1 command 0  spawn (routing-token issue) for each known name;
      - service 2 command 0x0a dcnOpenScanOutRegion (recorded, bounded);
      - service 2 command 0x11/0x12 MP1 error-detection enable/disable;
      - service 2 command 0x16 MP4 syshub TLB load (bounded entry count);
  * malformed framing, out-of-range fields and unknown service/op all fail
    through the explicit transport error bit rather than a fabricated success.

These assertions read only the observable doorbell result (bit0 done, bit1
error) and guest RAM the model is allowed to touch.  No firmware executes and
no cryptographic or authorization behaviour is involved: scanout/MP1/MP4 are
memory-access and error-reporting configuration, per the source comments.

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_sbl_sysmail -v
"""
import struct

from prospero.tests.sbl_harness import (
    SblMachineTestCase, MSG_PA, SBL_MBOX, SBL_A_CMD, SBL_A_PA_LO, SBL_A_PA_HI,
    PSP_BAR2,
)

DONE = 1
ERROR = 2

# Channel B doorbell (polled secure functions) and the C2P command mailbox.
SBL_B_CMD = SBL_MBOX + 0x54c
SBL_B_PA_LO = SBL_MBOX + 0x550
SBL_B_PA_HI = SBL_MBOX + 0x554
PSP_CMDRESP = SBL_MBOX + 0x570
PSP_CMDRESP_LO = PSP_CMDRESP + 4
PSP_CMDRESP_HI = PSP_CMDRESP + 8
PSP_READY = 0x80000000
GPU_BAR5 = 0xf0000000
FB_OFFSET = GPU_BAR5 + 0xe554


class TestSblSysMail(SblMachineTestCase):
    def _channel_a(self, cmd, msg):
        """Post a channel-A request and return the raw doorbell word."""
        buf = bytearray(bytes(msg).ljust(0x98, b'\0'))
        self.qt.memwrite(MSG_PA, buf)
        self.qt.writel(SBL_A_PA_LO, MSG_PA & 0xffffffff)
        self.qt.writel(SBL_A_PA_HI, MSG_PA >> 32)
        self.qt.writel(SBL_A_CMD, cmd << 8)
        return self.qt.readl(SBL_A_CMD)

    def _sysmail(self, service, payload, qlen=None, rlen=0):
        """Build a channel-A command-5 SysMail message and post it."""
        if qlen is None:
            qlen = len(payload)
        msg = bytearray(0x18 + max(len(payload), qlen))
        struct.pack_into('<IHH', msg, 0, 5, qlen, rlen)
        struct.pack_into('<Q', msg, 0x10, service)
        msg[0x18:0x18 + len(payload)] = payload
        return self._channel_a(5, msg)

    # ---- connect ---------------------------------------------------------
    def test_connect_completes_without_error(self):
        # Channel A command 2 is a bare doorbell completion; the shared-region
        # boot magic is intentionally left empty (no firmware identity).
        db = self._channel_a(2, bytearray(0x40))
        self.assertEqual(db & DONE, DONE)
        self.assertEqual(db & ERROR, 0)

    # ---- service 1: spawn routing tokens ---------------------------------
    def test_spawn_issues_distinct_tokens_for_known_names(self):
        # Each spawn of a known secure-module name issues a fresh routing token.
        handles = [self._spawn_service(n) for n in
                   (b'80021000', b'80021001', b'8002100B', b'8002100C')]
        self.assertTrue(all(h for h in handles))
        self.assertEqual(len(set(handles)), len(handles))

    def test_spawn_rejects_wrong_reply_length(self):
        # rlen must be 8 (u64 handle); any other reply length is refused.
        payload = bytearray(0x28)
        payload[0x18:0x20] = b'80021000'
        self.assertEqual(self._sysmail(1, payload, qlen=0x28, rlen=4) & ERROR,
                         ERROR)

    # ---- service 2: scanout region (0x0a) --------------------------------
    def _scanout(self, idx, base, size):
        payload = bytearray(0x20)
        struct.pack_into('<H', payload, 0, 0x0a)
        struct.pack_into('<I', payload, 8, idx)
        struct.pack_into('<QQ', payload, 0x10, base, size)
        return self._sysmail(2, payload, qlen=0x20)

    def test_scanout_region_accepts_page_aligned_request(self):
        for idx in (0, 4):
            self.assertEqual(self._scanout(idx, 0x20000000, 0x100000) & 3, DONE)

    def test_scanout_region_rejects_invalid_requests(self):
        for idx, base, size in (
                (5, 0x20000000, 0x100000),      # index out of range (>= 5)
                (0, 0x20000000, 0),             # zero size
                (0, 0x20000800, 0x100000),      # base not page aligned
                (0, 0x20000000, 0x100800)):     # size not page aligned
            with self.subTest(idx=idx, base=base, size=size):
                self.assertEqual(self._scanout(idx, base, size) & ERROR, ERROR)

    def test_scanout_region_rejects_wrong_qlen(self):
        payload = bytearray(0x20)
        struct.pack_into('<H', payload, 0, 0x0a)
        struct.pack_into('<QQ', payload, 0x10, 0x20000000, 0x100000)
        self.assertEqual(self._sysmail(2, payload, qlen=0x18) & ERROR, ERROR)

    # ---- service 2: MP1 error detection (0x11 / 0x12) --------------------
    def test_mp1_error_detection_toggle_accepted(self):
        for op in (0x11, 0x12):
            payload = bytearray(8)
            struct.pack_into('<H', payload, 0, op)
            self.assertEqual(self._sysmail(2, payload, qlen=8) & 3, DONE)

    def test_mp1_error_detection_rejects_wrong_qlen(self):
        payload = bytearray(0x10)
        struct.pack_into('<H', payload, 0, 0x11)
        self.assertEqual(self._sysmail(2, payload, qlen=0x10) & ERROR, ERROR)

    # ---- service 2: MP4 syshub TLB load (0x16) ---------------------------
    def _syshub(self, n, qlen=None):
        payload = bytearray(0xc + 32 * max(n, 0))
        struct.pack_into('<H', payload, 0, 0x16)
        struct.pack_into('<I', payload, 8, n)
        for i in range(max(n, 0)):
            struct.pack_into('<IIIIIIII', payload, 0xc + 32 * i,
                             i + 1, 0, 0x1000 * i, 0, 0, 0, 0, 0)
        return self._sysmail(2, payload, qlen=0xc + 32 * n if qlen is None else qlen)

    def test_syshub_tlb_load_accepts_bounded_entry_counts(self):
        for n in (1, 8, 15):
            with self.subTest(entries=n):
                self.assertEqual(self._syshub(n) & 3, DONE)

    def test_syshub_tlb_load_rejects_bad_counts_and_length(self):
        self.assertEqual(self._syshub(0) & ERROR, ERROR)        # zero entries
        self.assertEqual(self._syshub(16) & ERROR, ERROR)       # > 15 entries
        # Correct count field but a query length that does not match it.
        self.assertEqual(self._syshub(2, qlen=0xc + 32 * 3) & ERROR, ERROR)

    # ---- dispatch edges --------------------------------------------------
    def test_unknown_service_and_op_fail_explicitly(self):
        # Unmodelled service id.
        self.assertEqual(self._sysmail(3, struct.pack('<H', 0x0a).ljust(0x20, b'\0'),
                                       qlen=0x20) & ERROR, ERROR)
        # Known service 2 but an unimplemented op.
        self.assertEqual(self._sysmail(2, struct.pack('<H', 0x99).ljust(0x20, b'\0'),
                                       qlen=0x20) & ERROR, ERROR)
        # Wrong function word (not 5) is not a SysMail at all.
        msg = bytearray(0x40)
        struct.pack_into('<IHH', msg, 0, 7, 0x20, 0)
        struct.pack_into('<Q', msg, 0x10, 2)
        struct.pack_into('<H', msg, 0x18, 0x0a)
        self.assertEqual(self._channel_a(5, msg) & ERROR, ERROR)

    def test_sysmail_rejects_out_of_bounds_and_mmio_message(self):
        # qlen beyond the native 0x200 bound is refused before any state change.
        self.assertEqual(self._scanout_qlen(0x201) & ERROR, ERROR)
        # A message pointer into device MMIO must never be used as RAM.
        self.qt.writel(SBL_A_PA_LO, PSP_BAR2 & 0xffffffff)
        self.qt.writel(SBL_A_PA_HI, PSP_BAR2 >> 32)
        self.qt.writel(SBL_A_CMD, 5 << 8)
        self.assertEqual(self.qt.readl(SBL_A_CMD) & ERROR, ERROR)

    def _scanout_qlen(self, qlen):
        payload = bytearray(0x20)
        struct.pack_into('<H', payload, 0, 0x0a)
        return self._sysmail(2, payload, qlen=qlen)

    # ---- C2P command 0x79: synchronous SysMail -------------------------
    def _c2p_0x79(self, msg_pa):
        """Drive the C2P mailbox (psp.c): buffer PA then command 0x79."""
        self.qt.writel(PSP_CMDRESP_LO, msg_pa & 0xffffffff)
        self.qt.writel(PSP_CMDRESP_HI, msg_pa >> 32)
        self.qt.writel(PSP_CMDRESP, 0x79 << 16)
        return self.qt.readl(PSP_CMDRESP)

    def test_c2p_0x79_synchronous_sysmail_status(self):
        # The mailbox always completes (cmd field cleared, CMDRESP = READY);
        # the per-request outcome is the i32 status the firmware writes at
        # msg+0x10: 0 for a handled request, -5 (EIO) for an unhandled one.
        # Handled: a bounded service-2 scanout request.
        scan = bytearray(0x18 + 0x20)
        struct.pack_into('<IHH', scan, 0, 5, 0x20, 0)
        struct.pack_into('<Q', scan, 0x10, 2)
        struct.pack_into('<H', scan, 0x18, 0x0a)
        struct.pack_into('<I', scan, 0x18 + 8, 1)                 # idx
        struct.pack_into('<QQ', scan, 0x18 + 0x10, 0x20000000, 0x100000)
        self.qt.memwrite(MSG_PA, scan)
        self.assertEqual(self._c2p_0x79(MSG_PA), PSP_READY)
        self.assertEqual(struct.unpack('<i', self.qt.memread(MSG_PA + 0x10, 4))[0], 0)

        # Unhandled: an unknown service id -> explicit -5 status, still
        # completing the mailbox (not leaving it "busy").
        bad = bytearray(0x18 + 0x20)
        struct.pack_into('<IHH', bad, 0, 5, 0x20, 0)
        struct.pack_into('<Q', bad, 0x10, 3)
        struct.pack_into('<H', bad, 0x18, 0x0a)
        self.qt.memwrite(MSG_PA, bad)
        self.assertEqual(self._c2p_0x79(MSG_PA), PSP_READY)
        self.assertEqual(struct.unpack('<i', self.qt.memread(MSG_PA + 0x10, 4))[0], -5)

        # A second 0x79 after the first completed proves the mailbox is not
        # wedged "busy" (the regression commit 319905a fixed).
        self.qt.memwrite(MSG_PA, scan)
        self.assertEqual(self._c2p_0x79(MSG_PA), PSP_READY)
        self.assertEqual(struct.unpack('<i', self.qt.memread(MSG_PA + 0x10, 4))[0], 0)

    def test_c2p_0x79_status_never_reaches_device_registers(self):
        # A message address in MMIO is refused as a request; the -5 status
        # must not be stored there either: DCN_VM_FB_OFFSET would show it.
        self._cfgw(0x20, 0, 0, 0x24, GPU_BAR5)
        self._cfgw(0x20, 0, 0, 0x04, 0x0006)
        self.qt.writel(FB_OFFSET, 0x123456)
        self.assertEqual(self._c2p_0x79(FB_OFFSET - 0x10), PSP_READY)
        self.assertEqual(self.qt.readl(FB_OFFSET), 0x123456)

    # ---- Channel B: secure functions explicitly refused ----------------
    def test_channel_b_secure_functions_refused(self):
        # No SBL firmware services channel B; every function fails with the
        # error bit set (driver returns -EIO), never a fabricated success.
        for fn in (0, 1, 0x10, 0x55, 0x1234):
            hdr = bytearray(0x18)
            struct.pack_into('<IHH', hdr, 0, fn, 0x10, 0x10)
            self.qt.memwrite(MSG_PA, hdr)
            self.qt.writel(SBL_B_PA_LO, MSG_PA & 0xffffffff)
            self.qt.writel(SBL_B_PA_HI, MSG_PA >> 32)
            self.qt.writel(SBL_B_CMD, (fn & 0xff) << 8 or 0x100)
            db = self.qt.readl(SBL_B_CMD)
            with self.subTest(fn=fn):
                self.assertEqual(db & ERROR, ERROR)
                self.assertEqual(db & DONE, DONE)


if __name__ == '__main__':
    import unittest
    unittest.main()
