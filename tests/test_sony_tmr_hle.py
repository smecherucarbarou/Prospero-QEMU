"""Sony-specific reservation/completion policy; default lab policy stays strict."""
from dataclasses import replace
import struct
from types import SimpleNamespace
import unittest
from ps5lab.experimental_hv.sony_tmr_hle import SonyTmrHle
from ps5lab.experimental_hv.memory import GuestMemory,Region,MemoryFault
from ps5lab.experimental_hv.services import laboratory_registry
from ps5lab.x86_effects import Dependency

class SonyHleTests(unittest.TestCase):
    def request(self,h,identifier=1,address=0x14550000,length=0x20a0000,selector=0x14):
        return h.hypercall(SimpleNamespace(registers=dict(rax=selector,rbx=identifier,rcx=address,rdx=length)),None)

    def test_default_registry_remains_closed(self):
        self.assertNotIn(0x14,laboratory_registry().bindings)
        self.assertNotIn(0x15,laboratory_registry().bindings)
        h=SonyTmrHle();self.assertEqual(set(h.registry.bindings),{0x14,0x15})

    def test_invalid_and_duplicate_reservations_are_atomic(self):
        for changes in (dict(identifier=2),dict(address=1),dict(length=0),dict(length=1)):
            h=SonyTmrHle()
            with self.assertRaises(Dependency):self.request(h,**changes)
            self.assertEqual(h.transaction.phase,0)
        h=SonyTmrHle();self.request(h)
        old=h.transaction
        with self.assertRaises(Dependency):self.request(h)
        self.assertEqual(h.transaction,old)

    def test_ram_and_compensation(self):
        h=SonyTmrHle(dict(e820=[dict(type=1,base=0,end=0x100000)]))
        with self.assertRaises(Dependency):self.request(h)
        h=SonyTmrHle();self.request(h)
        with self.assertRaises(Dependency):self.request(h,identifier=6,selector=0x15)
        self.request(h,selector=0x15)
        self.assertEqual((h.transaction.phase,h.transaction.committed),(7,0))

    def test_two_native_descriptors_complete_with_existing_mailbox_policy(self):
        h=SonyTmrHle();pointer=0x70000
        for ident,address,length in ((1,0x14550000,0x20a0000),(6,0x16800000,0x2010000)):
            self.request(h,identifier=ident,address=address,length=length)
            raw=struct.pack('<4I2Q',32,0,ident,0xabcdef,address,length)
            mem=GuestMemory([Region(pointer,32,'lab-guest')],lambda a,n:raw[a-pointer:a-pointer+n])
            t=h.transaction;t.descriptor(mem,pointer)
            for op,phase in ((4,2),(1,3),(5,4),(2,5)):
                r=t.dispatch(SimpleNamespace(registers=dict(rdx=op,rcx=pointer,rsi=0x75 if op==1 else 0)),mem)
                self.assertEqual((r.status,r.outputs['r8']),(0,phase))
                t=replace(t,phase=phase,pointer=pointer,opaque=0xabcdef)
            h.transaction=replace(t,committed=t.committed|(1<<ident))
            bad=struct.pack('<4I2Q',32,1,ident,0xabcdef,address,length)
            mem.reader=lambda a,n:bad[a-pointer:a-pointer+n]
            with self.assertRaises(MemoryFault):t.descriptor(mem,pointer)
        self.assertEqual(h.transaction.committed,66)
    def test_same_root_reload_is_native_and_strictly_scoped(self):
        from capstone import Cs,CS_ARCH_X86,CS_MODE_64
        from ps5lab.x86_effects import predict
        md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
        insn=next(md.disasm(bytes.fromhex('0f22d9'),0xffffffff80aa47f7))
        r=dict(rip=insn.address,rcx=0x14575000,cr3=0x14575000,cr4=0x2006a0,eflags=2)
        reader=lambda a,n:bytes(n)
        with self.assertRaises(Dependency):predict(insn,r,reader)
        effect=predict(insn,r,reader,system_state={'_sony_tmr_hle_continue':True})
        self.assertEqual(effect['after']['cr3'],r['cr3'])
        self.assertEqual(effect['after']['rip'],insn.address+3)
        with self.assertRaises(Dependency):predict(insn,dict(r,rcx=0x12345000),reader,system_state={'_sony_tmr_hle_continue':True})
    def test_native_pat_types_and_default_off(self):
        from capstone import Cs,CS_ARCH_X86,CS_MODE_64
        from ps5lab.x86_effects import predict
        md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
        i=next(md.disasm(bytes.fromhex('0f30'),0xffffffff80aa47ff))
        r=dict(rip=i.address,rax=0x70406,rdx=0x10506,rcx=0x277,cs=0,eflags=2)
        read=lambda a,n:bytes(n)
        with self.assertRaises(Dependency):predict(i,r,read)
        e=predict(i,r,read,system_state={'_sony_tmr_hle_continue':True})
        self.assertEqual(e['after']['rip'],i.address+2)
        self.assertFalse(e['system_effects'][0]['internal_readback_verified'])
        with self.assertRaises(Dependency):predict(i,dict(r,rax=2),read,system_state={'_sony_tmr_hle_continue':True})
