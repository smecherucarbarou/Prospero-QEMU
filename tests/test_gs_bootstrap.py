import struct
import unittest
from unittest.mock import Mock
from ps5lab.gdb_remote import Remote,RemoteError
from ps5lab.gs_bootstrap import walk


class GSBootstrapTests(unittest.TestCase):
    def test_mixed_width_architectural_packet_keeps_inactive_base_distinct(self):
        remote=Remote(Mock());remote._core_abi_verified=True
        # Independent packet offsets: GPRs+RIP=136, flags+selectors=28.
        data=bytearray(236)
        struct.pack_into('<I',data,136,0x202)
        struct.pack_into('<I',data,160,0x10)
        struct.pack_into('<QQQ',data,164,0x1111,0x2222,0xffff800000003333)
        struct.pack_into('<Q',data,204,0x80000) # CR3
        remote.command=Mock(return_value=data.hex())
        state=remote.architectural_registers()
        self.assertEqual((state['eflags'],state['gs'],state['fs_base'],state['gs_base'],state['k_gs_base'],state['cr3']),
                         (0x202,0x10,0x1111,0x2222,0xffff800000003333,0x80000))
        remote.command.return_value=data[:200].hex()
        with self.assertRaisesRegex(RemoteError,'Truncated'):remote.architectural_registers()

    def test_unexpected_advertised_abi_is_rejected_before_reading_registers(self):
        remote=Remote(Mock());remote.command=Mock(return_value='l<feature><reg name="rax" bitsize="32"/></feature>')
        with self.assertRaisesRegex(RemoteError,'Unexpected architectural'):remote.architectural_registers()
        self.assertFalse(any(c.args[0]=='g' for c in remote.command.call_args_list))

    def test_walk_reads_physical_tables_and_distinguishes_nonpresent_noncanonical(self):
        tables=bytearray(0xb000)
        struct.pack_into('<Q',tables,0,0x81003)
        struct.pack_into('<Q',tables,0x1000,0x82003)
        struct.pack_into('<Q',tables,0x2000,0x400083)
        self.assertEqual(walk(tables,0x80000,0x1234)['physical'],0x401234)
        self.assertFalse(walk(tables,0x80000,1<<30)['translated'])
        self.assertEqual(walk(tables,0x80000,0xf000ff53f00103cf),dict(canonical=False,translated=False))
        struct.pack_into('<Q',tables,0,0x99003)
        with self.assertRaisesRegex(ValueError,'outside captured'):walk(tables,0x80000,0)
