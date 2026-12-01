"""VM tagging equivalence/negative fixtures; no Sony execution credit."""
import copy
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest
from ps5lab.pmap_lab import PmapMemory
from ps5lab.pmap_batch import (model_native_vm_pages,observe_batch,VM_PAGE_INIT_START,
    VM_PAGE_INIT_END,VM_PAGE_INIT_CODE,VM_PAGE_ARRAY)
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict
from ps5lab.paging_harness import diagnose
from ps5lab.native_cr3_lab import physical_regions
from test_native_cr3_lab import fixture
from test_globe_handoff import state


def setup(count=70,index=0):
    layout,_,controls=fixture();pointer=0xffffffff80e00000;data_pa=0x1100000
    code_page=VM_PAGE_INIT_START&-4096;global_page=VM_PAGE_ARRAY&-4096
    layout.map(code_page,0x1000000,executable=True,writable=False)
    layout.map(global_page,0x1001000,executable=False,writable=True)
    for offset in range(0,0x4000,4096):layout.map(pointer+offset,data_pa+offset,executable=False,writable=True)
    m=PmapMemory.__new__(PmapMemory);m.plan=dict(native_vm_page_init_batch=True,native_vm_boot_owner=True,
        segment_mapping=dict(segments=[]));m.active_cr3=True;m.cr3_access_entries={}
    m.firmware_aliases=[];m.firmware_walk_cache={};m.titania_compat=False;m.changed={}
    m.data=VM_PAGE_INIT_CODE+b'\x90'*15
    m.loads=[dict(vaddr=VM_PAGE_INIT_START,offset=0,filesz=len(m.data),memsz=len(m.data),flags=5)]
    m.pmap_regions=[dict(pa=p,size=len(b),va=None,name=f'table-{p:x}') for p,b in layout.regions_after()]
    m.buffers=[bytearray(b) for p,b in layout.regions_after()]
    code=bytearray(4096);code[VM_PAGE_INIT_START-code_page:VM_PAGE_INIT_START-code_page+32]=VM_PAGE_INIT_CODE
    globals_=bytearray(4096);struct.pack_into('<Q',globals_,VM_PAGE_ARRAY-global_page,pointer)
    for r,b in ((dict(pa=0x1000000,va=code_page,size=4096,name='code',readonly=True),code),
                (dict(pa=0x1001000,va=global_page,size=4096,name='globals'),globals_),
                (dict(pa=data_pa,va=pointer,size=0x4000,name='native-array',
                      owner='observed-native-vm-boot-selection',readonly=False),bytearray(b'\xa7'*0x4000))):
        m.pmap_regions.append(r);m.buffers.append(b)
    before=state(**controls,rip=VM_PAGE_INIT_START,rax=index,r12=count,rbx=1<<32,cs=32,
                 rcx=0x1122,rdx=0x3344,eflags=0x8d7)
    m.native_access_state=before
    return m,before


class NativeVmPageBatchTests(unittest.TestCase):
    def test_measured_batch_counters_must_be_adjacent_unique_qmp_replies(self):
        path=Path(__file__).resolve().parents[1]/'scripts/verify-mpbs-lab.py'
        spec=importlib.util.spec_from_file_location('qmp_counter_fixture',path)
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        with tempfile.TemporaryDirectory() as directory:
            source=Path(directory)/'qmp.json'
            rows=[{'return':dict(icount=n,mode='none')} for n in (4,12,20)]
            source.write_text(json.dumps(rows))
            self.assertEqual(module.batch_count_receipts(source,4,12)['events'],8)
            with self.assertRaisesRegex(ValueError,'unique adjacent'):module.batch_count_receipts(source,4,20)
            source.write_text(json.dumps(rows+rows))
            with self.assertRaisesRegex(ValueError,'unique adjacent'):module.batch_count_receipts(source,4,12)
            source.write_text(json.dumps([{'return':dict(icount=n,mode='record')} for n in (4,12,20)]))
            with self.assertRaisesRegex(ValueError,'unique adjacent'):module.batch_count_receipts(source,4,12)

    def test_closed_form_matches_all_scalar_effects_across_pages_and_partial_index(self):
        for count,index in ((1,0),(2,0),(70,0),(70,3)):
            memory,before=setup(count,index);old=copy.deepcopy(memory.buffers)
            result=model_native_vm_pages(memory,before,{});self.assertIsNotNone(result)
            scalar=copy.deepcopy(memory);current=dict(before);md=decoder();events=0
            while current['rip']!=VM_PAGE_INIT_END:
                i=instruction(md,scalar.loads,scalar.data,current['rip']);effect=predict(i,current,scalar.read)
                for w in effect['writes']:scalar.write(w['address'],bytes.fromhex(w['bytes_hex']))
                current=effect['after'];events+=1
            self.assertEqual(result['after'],current)
            self.assertEqual(result['events'],events)
            self.assertEqual(result['memory'].buffers,scalar.buffers)
            self.assertEqual(memory.buffers,old)

    def test_disabled_unsafe_context_code_owner_and_page_permissions_are_rejected(self):
        for update in (dict(cs=3),dict(eflags=0x202),dict(eflags=0x102),dict(eflags=0x10002),
                       dict(rbx=0),dict(rax=70),dict(r12=0)):
            m,b=setup();self.assertIsNone(model_native_vm_pages(m,dict(b,**update),{}))
        m,b=setup();m.plan['native_vm_page_init_batch']=False
        self.assertIsNone(model_native_vm_pages(m,b,{}))
        m,b=setup();m.buffers[-3][VM_PAGE_INIT_START&4095]^=1
        self.assertIsNone(model_native_vm_pages(m,b,{}))
        m,b=setup();m.pmap_regions[-1]['readonly']=True
        self.assertIsNone(model_native_vm_pages(m,b,{}))
        m,b=setup();m.pmap_regions[-1]['owner']='unproven'
        self.assertIsNone(model_native_vm_pages(m,b,{}))
        m,b=setup();target=m.pmap_regions[-1]['va']+8192
        slot=diagnose(physical_regions(m),b,40,target,1)['parts'][0]['walk']['steps'][-1]['entry_physical']
        r,buf=next((r,v) for r,v in zip(m.pmap_regions,m.buffers) if r['pa']<=slot<r['pa']+r['size'])
        value=struct.unpack_from('<Q',buf,slot-r['pa'])[0];struct.pack_into('<Q',buf,slot-r['pa'],value&~2)
        self.assertIsNone(model_native_vm_pages(m,b,{}))

    def test_existing_snapshot_engine_keeps_predicted_data_and_rejects_extra_stores(self):
        for corrupt in (False,True):
            memory,before=setup();prediction=model_native_vm_pages(memory,before,{})
            actual=copy.deepcopy(prediction['memory'].buffers)
            if corrupt:actual[-1][0x20]^=1
            class Session:
                executed=False
                def qmp(self,command,args=None):
                    if command=='query-replay':return dict(icount=prediction['events'] if self.executed else 0)
                    if command!='pmemsave':raise AssertionError(command)
                    n=next(n for n,r in enumerate(memory.pmap_regions) if r['pa']==args['val'])
                    Path(args['filename']).write_bytes(actual[n] if self.executed else memory.buffers[n])
                    return {}
            session=Session()
            class Remote:
                def memory(self,at,size):
                    if 0x60000<=at<0x61000 and size==16:
                        target=0xffffffff80200000+(at-0x60000)*16
                        return struct.pack('<HHBBHII',target&0xffff,32,0,0x8e,(target>>16)&0xffff,target>>32,0)
                    return memory.read(at,size)
                def command(self,command):
                    if command=='c':session.executed=True;return 'T05'
                    return 'OK'
                def architectural_registers(self):return prediction['after']
            with tempfile.TemporaryDirectory() as directory:
                args=(Remote(),session,Path(directory),before,
                      instruction(decoder(),memory.loads,memory.data,before['rip']),
                      dict(idt_base=0x60000,idt_limit=4095),memory)
                if corrupt:
                    with self.assertRaisesRegex(ValueError,'Unexplained'):observe_batch(*args)
                else:
                    result=observe_batch(*args)
                    self.assertEqual(result['state'],prediction['after'])
                    self.assertFalse(result['item']['retired'])
                    self.assertEqual(memory.buffers,actual)
