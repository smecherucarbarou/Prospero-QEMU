"""Pending native boot selections require real free bounds and existing RAM."""
import copy
from pathlib import Path
import struct
import tempfile
import unittest

from ps5lab.pmap_lab import (PmapMemory,PHYS_AVAIL,native_vm_boot_spec,install_vm_boot,
                            adopt_native_vm_boot,vm_boot_return_site)
from ps5lab.paging_harness import diagnose
from ps5lab.native_cr3_lab import physical_regions
from test_native_cr3_lab import fixture


class NativeVmBootOwnerTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.addCleanup(self.temp.cleanup)
        self.pa=0x1000000;self.size=0x100000;self.end=self.pa+self.size
        self.base=0xffffafe100000000;self.va=self.base+self.pa
        layout,_,controls=fixture()
        for offset in range(0,self.size,4096):layout.map(self.va+offset,self.pa+offset,writable=True,executable=False)
        m=PmapMemory.__new__(PmapMemory);self.memory=m
        m.firmware_aliases=[];m.firmware_walk_cache={};m.titania_compat=False
        m.pmap_regions=[dict(pa=p,size=len(b),va=None,name=f'table-{p:x}') for p,b in layout.regions_after()]
        m.buffers=[bytearray(b) for p,b in layout.regions_after()]
        m.pmap_regions.append(dict(pa=0x200000,va=self.base+0x200000,size=4096,name='existing-pmap',owner='observed-native-pmap-allocation'))
        m.buffers.append(bytearray(4096))
        self.free=struct.pack('<8Q',0xc00000,self.end,0x1400000,0x1500000,0,0,0,0)+bytes(0x200-64)
        self.globals={PHYS_AVAIL:self.free}
        m.read=lambda at,n:self.globals[at][:n] if at in self.globals else PmapMemory.read(m,at,n)
        self.tree='FlatView #0\n AS "memory", root: system\n 0000000000100000-0000000001ffffff (prio 0, ram): pc.ram @0000000000100000\n'
        Path(self.temp.name,'ram-memory-tree.txt').write_text(self.tree)
        m.plan=dict(native_vm_boot_owner=True,ram_profile_directory=self.temp.name,physical_reservations=[])
        self.ram=dict(e820=[dict(type=1,base=0x100000,end=0x2000000)])
        self.call=dict(rip=0xffffffff80d3442d,retired=True,mnemonic='call',
                       before=dict(rsi=self.pa,rdx=self.end),after=dict(rip=0xffffffff80aa62f0))
        self.returned=dict(controls,cs=32,rip=0xffffffff80d34432,rax=self.va)
        self.carve=dict(rip=0xffffffff80d343ba,retired=True,mnemonic='sub',
                        before=dict(rbx=self.end,r15=self.size),after=dict(rbx=self.pa))
        m.active_cr3=True;m.native_access_state=self.returned

    def spec(self,**kw):
        return native_vm_boot_spec(self.memory,kw.get('call',self.call),self.returned,
            kw.get('steps',[self.carve]),kw.get('ram',self.ram),kw.get('tree',self.tree),kw.get('receipts',[]))

    def test_actual_native_selection_installs_only_captured_existing_bytes(self):
        before=copy.deepcopy((self.call,self.returned,self.carve))
        spec=self.spec();raw=b'\xa7'*self.size
        self.assertEqual((spec['region']['pa'],spec['region']['size']),(self.pa,self.size))
        self.assertFalse(spec['native_free_cursor_commit_observed'])
        self.assertEqual(len(spec['walks']),256)
        install_vm_boot(self.memory,spec,raw)
        self.assertEqual(self.memory.read(self.va,32),raw[:32])
        self.memory.write(self.va,b'native');self.assertEqual(self.memory.read(self.va,6),b'native')
        self.assertEqual((self.call,self.returned,self.carve),before)
        with self.assertRaisesRegex(ValueError,'overlaps'):install_vm_boot(self.memory,spec,raw)

    def test_disabled_missing_carve_and_unproven_cursor_are_rejected(self):
        self.memory.plan['native_vm_boot_owner']=False
        with self.assertRaisesRegex(ValueError,'disabled'):self.spec()
        self.memory.plan['native_vm_boot_owner']=True
        with self.assertRaisesRegex(ValueError,'missing'):self.spec(steps=[])
        bad=copy.deepcopy(self.carve);bad['after']['rbx']+=0x4000
        with self.assertRaisesRegex(ValueError,'geometry'):self.spec(steps=[bad])
        with self.assertRaisesRegex(ValueError,'descending'):
            self.spec(receipts=[dict(region=dict(pa=self.pa),free_range=[0xc00000,self.end])])

    def test_nested_native_metadata_selection_uses_the_same_proven_cursor(self):
        self.assertIsNone(vm_boot_return_site(self.memory.plan,0xffffffff8076bf5f))
        self.memory.plan['native_vm_boot_contract_version']=2
        high=self.end+self.size
        self.globals[PHYS_AVAIL]=struct.pack('<6Q',0xc00000,high,0x1400000,0x1500000,0,0)+bytes(0x200-48)
        priors=[]
        for index,pa in enumerate((self.end+0x8000,self.end+0x4000,self.end)):
            end=high if not index else priors[-1]['pa']
            prior=dict(pa=pa,va=self.base+pa,size=end-pa,name=f'previous-native-vm-{index}',
                       owner='observed-native-vm-boot-selection',readonly=False)
            self.memory.pmap_regions.append(prior);self.memory.buffers.append(bytearray(prior['size']));priors.append(prior)
        self.call['rip']=0xffffffff8076bf5a;self.returned['rip']=0xffffffff8076bf5f
        self.carve=dict(rip=0xffffffff8076bf4f,retired=True,mnemonic='sub',
                        before=dict(rbx=self.end,rcx=self.size),after=dict(rbx=self.pa))
        receipts=[dict(region=prior,free_range=[0xc00000,high]) for prior in priors]
        spec=self.spec(receipts=receipts)
        self.assertEqual((spec['region']['pa'],spec['region']['size']),(self.pa,self.size))
        self.assertEqual(spec['carve_rip'],0xffffffff8076bf4f)
        self.assertFalse(spec['native_free_cursor_commit_observed'])
        self.memory.plan['native_vm_boot_contract_version']=1
        with self.assertRaisesRegex(ValueError,'Unverified'):self.spec(receipts=receipts)
        self.memory.plan['native_vm_boot_contract_version']=2
        self.assertIsNone(vm_boot_return_site(self.memory.plan,0xffffffff8076bf5f,4))
        self.call['before']['rdx']+=0x4000
        with self.assertRaisesRegex(ValueError,'geometry'):self.spec(receipts=receipts)

    def test_reserved_io_overlap_and_last_page_permissions_are_rejected(self):
        with self.assertRaisesRegex(ValueError,'usable RAM'):
            self.spec(ram=dict(e820=[dict(type=2,base=0x100000,end=0x2000000)]))
        with self.assertRaisesRegex(ValueError,'live pc.ram'):self.spec(tree=self.tree.replace(', ram)',', i/o)'))
        self.memory.plan['physical_reservations']=[dict(start=self.pa,end=self.pa+4096)]
        with self.assertRaisesRegex(ValueError,'reservation'):self.spec()
        self.memory.plan['physical_reservations']=[]
        walk=diagnose(physical_regions(self.memory),self.returned,40,self.va+self.size-4096,1)['parts'][0]['walk']
        slot=walk['steps'][-1]['entry_physical']
        region,buffer=next((r,b) for r,b in zip(self.memory.pmap_regions,self.memory.buffers) if r['pa']<=slot<r['pa']+r['size'])
        value=struct.unpack_from('<Q',buffer,slot-region['pa'])[0]
        struct.pack_into('<Q',buffer,slot-region['pa'],value&~2)
        with self.assertRaisesRegex(ValueError,'not writable'):self.spec()

    def test_snapshot_mismatch_never_grants_ownership(self):
        test=self
        class Session:
            def __init__(self):self.events=[];self.count=0
            def qmp(self,command,args):
                if command=='human-monitor-command':result=test.tree
                elif command=='pmemsave':
                    self.count+=1
                    test.assertEqual((args['val'],args['size']),(test.pa,test.size))
                    Path(args['filename']).write_bytes(bytes([self.count])*test.size);result={}
                else:raise AssertionError(command)
                self.events.append({'return':result});return result
        class Remote:
            def memory(self,at,n):return test.free if at==PHYS_AVAIL else b'\x01'*n
        count=len(self.memory.pmap_regions)
        with self.assertRaisesRegex(ValueError,'differs'):
            adopt_native_vm_boot(Remote(),Session(),Path(self.temp.name),self.memory,self.call,
                                 self.returned,[self.carve],self.ram,[])
        self.assertEqual(len(self.memory.pmap_regions),count)
