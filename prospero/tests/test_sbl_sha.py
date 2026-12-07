# SPDX-License-Identifier: MIT
"""Standard hashing through the live full-system PSP doorbell, authored inputs.

No Sony digest capture, key, SELF container, authentication or ucred fixture.
Only the evidenced keyless INIT|FINAL request is accepted.
"""
import hashlib
import struct

from prospero.tests.sbl_harness import SblMachineTestCase, SRC_PA, PSP_BAR2

STATE = 0x1040000
STATE_B = 0x1040100


class TestSblSha(SblMachineTestCase):
    def setUp(self):
        super().setUp()
        self.sha_handle = self._spawn_service(b'80021001')

    def request(self, data, algorithm=2, flags=3, state=STATE, source=SRC_PA,
                handle=None, mode=0, bits=None, length=None):
        if data and source == SRC_PA:
            self.qt.memwrite(source, data)
        msg = bytearray(0x98)
        struct.pack_into('<QQ', msg, 0x10, self.sha_handle if handle is None else handle, 3)
        struct.pack_into('<BBBB', msg, 0x20, flags, algorithm, mode, 0)
        n = len(data) if length is None else length
        struct.pack_into('<I', msg, 0x28, n)
        struct.pack_into('<QQQ', msg, 0x30, n * 8 if bits is None else bits, state, source)
        return self._sbl_call(msg)

    def test_sha256_fixed_known_answers_and_native_scratch_byte_order(self):
        for data, expected in (
            (b'', 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'),
            (b'abc', 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad')):
            self.qt.memwrite(STATE - 4, b'\x71' * 72)
            self.assertEqual(self.request(data, source=SRC_PA if data else 0) & 3, 1)
            raw = self.qt.memread(STATE, 32)
            self.assertEqual(raw[::-1].hex(), expected)
            self.assertEqual(self.qt.memread(STATE - 4, 4), b'\x71' * 4)
            self.assertEqual(self.qt.memread(STATE + 32, 36), b'\x71' * 36)

    def test_sha_family_independent_oracle_and_multi_block_input(self):
        for algorithm, name in enumerate(('sha1', 'sha224', 'sha256', 'sha384', 'sha512')):
            for data in (b'abc', bytes(range(256)) * 65 + b'end'):
                with self.subTest(algorithm=name, bytes=len(data)):
                    self.qt.memwrite(STATE, b'\x71' * 64)
                    result = self.request(data, algorithm=algorithm)
                    if algorithm == 1 and result & 2:
                        # The GLib QCrypto backend lacks SHA-224. It must fail
                        # without a digest; builds with a provider test the KAT.
                        self.assertEqual(self.qt.memread(STATE, 64), b'\x71' * 64)
                        continue
                    self.assertEqual(result & 3, 1)
                    expected = hashlib.new(name, data).digest()
                    self.assertEqual(self.qt.memread(STATE, len(expected))[::-1], expected)
                    self.assertEqual(self.qt.memread(SRC_PA, len(data)), data)

    def test_invalid_requests_preserve_digest_and_reject_unimplemented_phases(self):
        cases = [dict(algorithm=5), dict(algorithm=255), dict(flags=0), dict(flags=1),
                 dict(flags=2), dict(flags=7), dict(mode=1), dict(bits=63),
                 dict(source=0), dict(source=0xfffffffffffffff0), dict(source=PSP_BAR2),
                 dict(source=0x40000000), dict(handle=0x7777),
                 dict(length=16 * 1024 * 1024 + 1)]
        for fields in cases:
            with self.subTest(fields=fields):
                self.qt.memwrite(STATE, b'\x71' * 64)
                self.assertEqual(self.request(b'12345678', **fields) & 2, 2)
                self.assertEqual(self.qt.memread(STATE, 64), b'\x71' * 64)
        for destination in (0, 0xfffffffffffffff0, PSP_BAR2, 0x40000000):
            self.assertEqual(self.request(b'abc', state=destination) & 2, 2)
        # Opcode 3 sent to another spawned module is not SHA.
        # Service routing must never hash into this destination through it.
        self.qt.memwrite(STATE, b'\x71' * 64)
        self.request(b'12345678', handle=self.service_handle)
        self.assertEqual(self.qt.memread(STATE, 64), b'\x71' * 64)

    def test_independent_operations_and_reset_revoke_service_without_fake_digest(self):
        for data, state in ((b'first', STATE), (b'second', STATE_B), (b'third', STATE)):
            self.assertEqual(self.request(data, state=state) & 3, 1)
            self.assertEqual(self.qt.memread(state, 32)[::-1], hashlib.sha256(data).digest())
        self.assertEqual(self.qt.memread(STATE_B, 32)[::-1], hashlib.sha256(b'second').digest())
        old_handle = self.sha_handle
        self.qmp.cmd('system_reset')
        self._init_psp_pci()
        self.qt.memwrite(STATE, b'\x71' * 64)
        self.assertEqual(self.request(b'after reset') & 2, 2)
        self.assertEqual(self.qt.memread(STATE, 64), b'\x71' * 64)
        self.sha_handle = self._spawn_service(b'80021001')
        self.assertNotEqual(self.sha_handle, old_handle)
        self.assertEqual(self.request(b'after reset') & 3, 1)
        self.assertEqual(self.qt.memread(STATE, 32)[::-1], hashlib.sha256(b'after reset').digest())
