"""RSP buffering preserves framing, checksums and read-only commands."""
import unittest
from ps5lab.gdb_remote import Remote,RemoteError,MAX_PACKET_PAYLOAD


def packet(text):
    raw=text.encode('ascii')
    return b'$'+raw+b'#'+f'{sum(raw)&255:02x}'.encode()


class SocketFixture:
    def __init__(self,chunks):self.chunks=list(chunks);self.sent=[];self.recv_calls=0
    def settimeout(self,value):pass
    def sendall(self,value):self.sent.append(value)
    def recv(self,size):
        self.recv_calls+=1
        return self.chunks.pop(0) if self.chunks else b''


class RemoteBufferTests(unittest.TestCase):
    def test_fragmented_64k_memory_read_keeps_exact_bytes_checksum_and_ack(self):
        raw=bytes(range(256))*256;stream=b'+'+packet(raw.hex())
        sock=SocketFixture([stream[n:n+4096] for n in range(0,len(stream),4096)])
        remote=Remote(sock)
        self.assertEqual(remote.memory(0x10000,len(raw)),raw)
        self.assertEqual(remote.log,[{'send':'m10000,10000'},{'receive':raw.hex()}])
        self.assertEqual(sock.sent,[packet('m10000,10000'),b'+'])

    def test_advertised_packet_bound_still_rejects_oversized_payload(self):
        stream=b'$'+b'0'*(MAX_PACKET_PAYLOAD+1)
        sock=SocketFixture([stream[n:n+4096] for n in range(0,len(stream),4096)])
        with self.assertRaisesRegex(RemoteError,'too large'):Remote(sock).receive()

    def test_coalesced_ack_packets_and_next_command(self):
        sock=SocketFixture([b'+'+packet('01020304')+b'+'+packet('OK')]);r=Remote(sock)
        self.assertEqual(r.memory(0x8000,4),bytes.fromhex('01020304'))
        self.assertEqual(r.command('qSupported'),'OK')
        self.assertEqual(sock.recv_calls,1)
        self.assertEqual(sock.sent,[packet('m8000,4'),b'+',packet('qSupported'),b'+'])

    def test_arbitrary_fragmentation_and_escaped_payload(self):
        stream=b'+'+packet('A}'+chr(ord('$')^0x20)+'B')
        sock=SocketFixture([bytes([v]) for v in stream]);r=Remote(sock)
        self.assertEqual(r.command('qSupported'),'A$B')

    def test_bad_checksum_short_payload_and_disconnect_are_rejected(self):
        for raw in (b'+$01#00',b'+'+packet('01'),b'+$01'):
            with self.assertRaises(RemoteError):Remote(SocketFixture([raw])).memory(0,2)


if __name__=='__main__':unittest.main()
