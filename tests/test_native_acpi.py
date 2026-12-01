"""ACPI provenance, physical boundaries and native remapping policy."""
import copy
from pathlib import Path
import tempfile
import unittest

from ps5lab.pmap_lab import PmapMemory,native_acpi_spec,install_acpi_pool,adopt_native_acpi
from ps5lab.x86_effects import Dependency
from test_native_cr3_lab import fixture


class NativeAcpiTests(unittest.TestCase):
    def setUp(self):
        self.directory=tempfile.TemporaryDirectory();self.addCleanup(self.directory.cleanup)
        self.tree='FlatView #0\n AS "memory", root: system\n 0000000000100000-00000000bfffffff (prio 0, ram): pc.ram @0000000000100000\n'
        Path(self.directory.name,'ram-memory-tree.txt').write_text(self.tree)
        layout,_,controls=fixture();self.va=0xffffffff88c0e000;self.rsdp_va=0xffffffff88c10000
        layout.map(self.va,0xbffe2000,writable=True,executable=False)
        layout.map(self.rsdp_va,0xf5000,writable=True,executable=False)
        rows=layout.regions_after();m=PmapMemory.__new__(PmapMemory);self.memory=m
        m.firmware_aliases=[];m.firmware_walk_cache={};m.titania_compat=False
        m.pmap_regions=[dict(pa=p,size=len(b),va=None,name=f'table-{p:x}') for p,b in rows]
        m.buffers=[bytearray(b) for p,b in rows]
        rsdp=bytearray(b'RSD PTR '+bytes(8)+(0xbffe22c5).to_bytes(4,'little'))
        rsdp[8]=(-sum(rsdp))%256
        m.pmap_regions.append(dict(pa=0xf5000,va=self.rsdp_va,size=20,name='rsdp',readonly=True,owner='observed-native-firmware-read'))
        m.buffers.append(rsdp)
        m.plan=dict(native_acpi_reads=True,ram_profile_directory=self.directory.name,physical_reservations=[])
        self.ram=dict(e820=[dict(base=0xbffe0000,end=0xc0000000,length=0x20000,type=2)])
        self.step=dict(rip=0xffffffff80a9b20c,bytes_hex='418b7f10',retired=True,
                       before=dict(r15=self.rsdp_va),after=dict(controls,cs=32,rip=0xffffffff80a9b210,rdi=0xbffe22c5),
                       reads=[dict(address=self.rsdp_va+16,bytes_hex='c522febf')])
        m.active_cr3=True;m.native_access_state=self.step['after']

    def test_exact_backing_readonly_and_no_implicit_boundary_extension(self):
        spec=native_acpi_spec(self.memory,self.step,self.ram,self.tree)
        raw=bytearray(0x20000);raw[0x22c5:0x22c9]=b'RSDT'
        install_acpi_pool(self.memory,spec,raw)
        self.assertEqual(self.memory.read(self.va+0x2c5,4),b'RSDT')
        with self.assertRaises(Dependency):self.memory.write(self.va+0x2c5,b'fake')
        with self.assertRaises(Dependency):self.memory.fill(self.va+0x2c5,4,b'x')
        self.assertIsNone(self.memory.region(self.va+0x1000,1))
        with self.assertRaisesRegex(ValueError,'overlaps'):install_acpi_pool(self.memory,spec,raw)

    def test_rejects_disabled_bad_rsdp_pointer_and_nonreserved_or_io_backing(self):
        self.memory.plan['native_acpi_reads']=False
        with self.assertRaisesRegex(ValueError,'disabled'):native_acpi_spec(self.memory,self.step,self.ram,self.tree)
        self.memory.plan['native_acpi_reads']=True
        bad=copy.deepcopy(self.step);bad['after']['rdi']+=1
        with self.assertRaisesRegex(ValueError,'provenance'):native_acpi_spec(self.memory,bad,self.ram,self.tree)
        self.memory.buffers[-1][8]^=1
        with self.assertRaisesRegex(ValueError,'provenance'):native_acpi_spec(self.memory,self.step,self.ram,self.tree)
        self.memory.buffers[-1][8]^=1
        bad=copy.deepcopy(self.ram);bad['e820'][0]['type']=1
        with self.assertRaisesRegex(ValueError,'reserved'):native_acpi_spec(self.memory,self.step,bad,self.tree)
        with self.assertRaisesRegex(ValueError,'backing'):native_acpi_spec(self.memory,self.step,self.ram,self.tree.replace(', ram)',', i/o)'))

    def test_rejects_snapshot_length_overlap_and_changed_live_backing(self):
        spec=native_acpi_spec(self.memory,self.step,self.ram,self.tree)
        with self.assertRaisesRegex(ValueError,'Incomplete'):install_acpi_pool(self.memory,spec,b'')
        self.memory.plan['physical_reservations']=[dict(start=0xbffe0000,end=0xbffe1000)]
        with self.assertRaisesRegex(ValueError,'reservation'):install_acpi_pool(self.memory,spec,bytes(0x20000))
        with self.assertRaisesRegex(ValueError,'profile'):native_acpi_spec(self.memory,self.step,self.ram,self.tree.replace('00100000-','00101000-'))

    def test_live_adoption_requires_two_identical_snapshots_and_virtual_readback(self):
        self.tree=self.tree.replace('\n','\r\n')
        test=self
        class Session:
            def __init__(self,changed=False):self.events=[];self.saves=0;self.changed=changed
            def qmp(self,command,arguments):
                if command=='human-monitor-command':value=test.tree
                elif command=='pmemsave':
                    self.saves+=1
                    self.assert_geometry(arguments)
                    Path(arguments['filename']).write_bytes(bytes([self.changed and self.saves==2])*arguments['size'])
                    value={}
                else:raise AssertionError(command)
                self.events.append({'return':value});return value
            def assert_geometry(self,arguments):
                test.assertEqual((arguments['val'],arguments['size']),(0xbffe0000,0x20000))
        class Remote:
            def __init__(self,changed=False):self.changed=changed
            def memory(self,at,size):
                test.assertEqual((at,size),(test.rsdp_va,20))
                return bytes(20) if self.changed else test.memory.read(at,size)
        count=len(self.memory.pmap_regions);run=Path(self.directory.name)
        with self.assertRaisesRegex(ValueError,'snapshots differ'):
            adopt_native_acpi(Remote(),Session(True),run,self.memory,self.step,self.ram)
        self.assertEqual(len(self.memory.pmap_regions),count)
        with self.assertRaisesRegex(ValueError,'virtual readback'):
            adopt_native_acpi(Remote(True),Session(),run,self.memory,self.step,self.ram)
        self.assertEqual(len(self.memory.pmap_regions),count)
        receipt=adopt_native_acpi(Remote(),Session(),run,self.memory,self.step,self.ram)
        self.assertEqual(len(self.memory.pmap_regions),count+1)
        self.assertFalse(receipt['allocation_created_by_host'])
        self.assertEqual(Path(receipt['tree_path']).read_bytes(),self.tree.encode())

    def test_bulk_elf_access_preserves_single_owner_permissions_and_relocations(self):
        m=self.memory;va=0xffffffff84289000
        m.loads=[dict(vaddr=va,memsz=0x20000,filesz=0,offset=0,flags=6)]
        m.allocations=[];m.pending=[];m.data=b'';m.changed={};m.synthetic=[]
        with self.assertRaisesRegex(Dependency,'large-access'):m.check(va+0x4f0,0x10000,write=True)
        m.plan['native_elf_bulk_access']=True
        m.check(va+0x4f0,0x10000,write=True)
        m.write(va+0x4f0,b'x'*0x10000)
        self.assertEqual(m.read(va+0x4f0,0x10000),b'x'*0x10000)
        for at,size in ((va-1,0x10000),(va+0x18000,0x10000),(va,0x10001)):
            with self.assertRaises(Dependency):m.check(at,size,write=True)
        m.loads[0]['flags']=4
        with self.assertRaises(Dependency):m.check(va,0x10000,write=True)
        m.loads[0]['flags']=7
        with self.assertRaises(Dependency):m.check(va,0x10000,write=True)
        m.loads[0]['flags']=6;m.pending=[va+0x100]
        with self.assertRaisesRegex(Dependency,'unresolved-file-backed-relocation'):
            m.read(va,0x10000)

    def test_snapshot_bulk_uses_existing_elf_owner_and_page_chunks_with_pattern_phase(self):
        from ps5lab.pmap_lab import elf_bulk_owner,read_bulk_model,observe_rep
        from types import SimpleNamespace
        m=self.memory;va=0xffffffff84299000;at=va+0x531;size=0x20000
        m.loads=[dict(vaddr=va,memsz=0x40000,filesz=0,offset=0,flags=6)]
        m.allocations=[];m.pending=[];m.data=b'';m.changed={};m.synthetic=[]
        m.plan['segment_mapping']=dict(segments=[dict(index=4,permissions='RW-',link_vaddr=va,
                                                       staging_physical=0x14089000,memory_bytes=0x40000)])
        self.assertIsNone(elf_bulk_owner(m,at,size))
        m.plan['native_elf_bulk_access']=True
        owner=elf_bulk_owner(m,at,size)
        self.assertEqual(owner['pa']+at-owner['va'],0x14089531)
        self.assertEqual(read_bulk_model(m,at,size),bytes(size))
        for flags in (0x100,0x200,0x10000):
            before=dict(rdi=at,rcx=size//8,rax=0,eflags=flags,cs=0x20)
            with self.assertRaisesRegex(Dependency,'unsafe-context'):
                observe_rep(None,None,None,before,SimpleNamespace(mnemonic='rep stosq'),None,m,None)
        pattern=bytes(range(8));m.fill(at,size,pattern)
        self.assertEqual(read_bulk_model(m,at,size),pattern*(size//8))
        before=dict(m.changed)
        with self.assertRaisesRegex(ValueError,'outside'):m.fill(va+0x38000,size,pattern)
        self.assertEqual(m.changed,before)
        self.assertIsNone(elf_bulk_owner(m,va,64*1024*1024+1))
        m.loads[0]['flags']=4
        with self.assertRaises(Dependency):m.fill(at,size,pattern)
