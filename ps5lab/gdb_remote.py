"""Small bounded QEMU RSP observer: hardware breakpoints, reads and single-step.

No guest memory/register writes, debugger-injected instructions or kernel patches.
Only used on our own loopback QEMU child, using its documented x86-64 register ABI.
"""
import socket
from .harness import write_json

# Pinned QEMU gdbstub/internals.h advertises this payload bound. A bounded
# 64-KiB memory observation needs 131072 hex characters before framing.
MAX_PACKET_PAYLOAD = 131104

class RemoteError(RuntimeError): pass


class Remote:
    def __init__(self, connection):
        self.socket = connection
        self.socket.settimeout(15)
        self.log = []
        self._received = b''
        self._received_at = 0

    def byte(self):
        # Preserve the exact packet/checksum/ACK protocol while avoiding a
        # socket syscall per hex digit in every architectural register packet.
        if self._received_at == len(self._received):
            self._received = self.socket.recv(4096)
            self._received_at = 0
            if not self._received: raise RemoteError("GDB peer disconnected")
        value = self._received[self._received_at:self._received_at+1]
        self._received_at += 1
        return value

    def send(self, command):
        payload = command.encode("ascii")
        self.log.append({"send": command})
        self.socket.sendall(b"$" + payload + b"#" + f"{sum(payload) & 255:02x}".encode())
        if self.byte() != b"+": raise RemoteError("GDB packet not acknowledged")

    def receive(self):
        while self.byte() != b"$": pass
        payload = bytearray()
        while (value := self.byte()) != b"#":
            payload += value
            if len(payload) > MAX_PACKET_PAYLOAD: raise RemoteError("GDB packet too large")
        checksum = self.byte() + self.byte()
        if int(checksum, 16) != sum(payload) & 255: raise RemoteError("GDB checksum mismatch")
        self.socket.sendall(b"+")
        decoded = bytearray(); index = 0
        while index < len(payload):
            value = payload[index]; index += 1
            if value == 0x7d:
                if index == len(payload): raise RemoteError("Truncated GDB escape")
                value = payload[index] ^ 0x20; index += 1
            if value == 0x2a: raise RemoteError("Unexpected GDB run-length encoding")
            decoded.append(value)
        result = decoded.decode("ascii")
        self.log.append({"receive": result})
        return result

    def command(self, command):
        self.send(command)
        result = self.receive()
        if result.startswith("E"): raise RemoteError(f"GDB command {command}: {result}")
        return result

    def memory(self, address, length):
        result = bytes.fromhex(self.command(f"m{address:x},{length:x}"))
        if len(result) != length: raise RemoteError("GDB memory read size mismatch")
        return result

    def registers(self, full=False):
        data = bytes.fromhex(self.command("g"))
        if len(data) < 136: raise RemoteError("Expected QEMU x86-64 register packet")
        regs = [int.from_bytes(data[i:i+8], "little") for i in range(0, 136, 8)]
        if full:
            names=("rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp",*(f"r{i}" for i in range(8,16)),"rip")
            return dict(zip(names,regs))
        return {"rax": regs[0], "rcx": regs[2], "rsp": regs[7], "rip": regs[16]}

    def architectural_registers(self):
        """Read QEMU's x86-64 core ABI, including the inactive GS base.

        Validate the advertised register layout first; never infer these MSRs
        from selectors or inject RDMSR into the stopped guest.
        """
        import xml.etree.ElementTree as ET
        names = ["rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp",
                 *(f"r{i}" for i in range(8,16)),"rip","eflags",
                 "cs","ss","ds","es","fs","gs","fs_base","gs_base","k_gs_base",
                 "cr0","cr2","cr3","cr4","cr8","efer"]
        sizes = [8]*17 + [4]*7 + [8]*9
        if not getattr(self, '_core_abi_verified', False):
            xml = ''; offset = 0
            while True:
                part = self.command(f'qXfer:features:read:i386-64bit.xml:{offset:x},1000')
                if part[:1] not in ('m','l'): raise RemoteError('Core XML unavailable')
                xml += part[1:]; offset += len(part)-1
                if offset > 32768: raise RemoteError('Core XML too large')
                if part[0] == 'l': break
            layout = [(r.attrib['name'],int(r.attrib['bitsize'])//8)
                      for r in ET.fromstring(xml).findall('reg')]
            if layout[:len(names)] != list(zip(names,sizes)):
                raise RemoteError('Unexpected architectural register ABI')
            self._core_abi_verified = True
        data = bytes.fromhex(self.command('g'))
        if len(data) < sum(sizes): raise RemoteError('Truncated architectural registers')
        result = {}; offset = 0
        for name, size in zip(names,sizes):
            result[name] = int.from_bytes(data[offset:offset+size], 'little'); offset += size
        return result
