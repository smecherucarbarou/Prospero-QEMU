"""Bounded native-call batch fixtures; authored data has zero Sony credit."""
import copy
from pathlib import Path
import struct
import tempfile
import unittest
from ps5lab.pmap_batch import (model_native_vm_freepages,native_batch_stack,observe_batch,audit_free_page_tables,
                              VM_FREE_START,VM_FREE_END,VM_FREE_CODE,execute_vm_free_chunk)
from ps5lab.pmap_lab import PmapMemory,PHYS_AVAIL
from ps5lab.paging_harness import NativePagingExtension
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict
from test_globe_handoff import state

STACK=0xffffffff84756000
STACK_PA=0x1004000
ARRAY=0xffffffff80e00000
HELPER=0xffffffff80814930


class StackMemory(PmapMemory):
    def check(self,at,size,write=False):
        if STACK<=at and at+size<=STACK+len(self.stack_buffer):return
        return super().check(at,size,write)
    def read(self,at,size):
        if STACK<=at and at+size<=STACK+len(self.stack_buffer):return bytes(self.stack_buffer[at-STACK:at-STACK+size])
        return super().read(at,size)
    def write(self,at,raw,initial=False):
        if STACK<=at and at+len(raw)<=STACK+len(self.stack_buffer):self.stack_buffer[at-STACK:at-STACK+len(raw)]=raw
        else:super().write(at,raw,initial=initial)


def setup(pages=3,extra_mappings=(),helper_code=None):
    lo=0x2000000;hi=lo+pages*0x4000
    helper=(bytes.fromhex('554889e54881ee')+struct.pack('<I',lo)+bytes.fromhex('48c1ee0e486bf67848b8')+
            struct.pack('<Q',ARRAY)+bytes.fromhex('4801c648ff065dc3'))
    if helper_code is not None:helper=helper_code
    root=VM_FREE_CODE+b'\x90'*15;helper+=b'\x90'*15
    base=0x400000;tables=bytearray(3*4096);arena=dict(pa=0x800000,size=16*4096)
    struct.pack_into('<Q',tables,511*8,base+4096|3);struct.pack_into('<Q',tables,4096+510*8,base+8192|3)
    controls=dict(cr0=0x80010033,cr3=base,cr4=0x20,efer=0xd00)
    layout=NativePagingExtension([(base,tables),(arena['pa'],bytes(arena['size']))],
        [dict(pa=base,size=len(tables)),arena],controls,arena)
    mappings=[(VM_FREE_START&-4096,0x1000000,4096,True),(HELPER&-4096,0x1001000,4096,True),
              (PHYS_AVAIL&-4096,0x1002000,4096,False),(ARRAY,0x1100000,0x4000,False),
              *extra_mappings,(STACK,STACK_PA,0x4000,False)]
    for va,pa,size,execute in mappings:
        for offset in range(0,size,4096):layout.map(va+offset,pa+offset,writable=not execute,executable=execute)
    memory=StackMemory.__new__(StackMemory);memory.stack_buffer=bytearray(b'\xa7'*0x4000)
    memory.plan=dict(native_vm_freepages_batch=True,native_vm_page_init_batch=True,native_loader_allocation_continuity=True,
        stack_va=STACK,stack_bytes=0x4000,mappings=[dict(va=STACK,pa=STACK_PA,size=0x4000,role='Stack bytes requested by original kernel constant')],
        physical_reservations=[dict(start=STACK_PA,end=STACK_PA+0x4000)],segment_mapping=dict(segments=[]))
    memory.active_cr3=True;memory.cr3_access_entries={};memory.firmware_aliases=[];memory.firmware_walk_cache={}
    memory.titania_compat=False;memory.changed={};memory.data=root+helper
    memory.loads=[dict(vaddr=VM_FREE_START,offset=0,filesz=len(root),memsz=len(root),flags=5),
                  dict(vaddr=HELPER,offset=len(root),filesz=len(helper),memsz=len(helper),flags=5)]
    memory.pmap_regions=[dict(pa=p,size=len(b),va=None,name=f'table-{p:x}') for p,b in layout.regions_after()]
    memory.buffers=[bytearray(b) for p,b in layout.regions_after()]
    for index,(va,pa,size,execute) in enumerate(mappings[:-1]):
        buffer=bytearray(size)
        if index==0:buffer[VM_FREE_START-va:VM_FREE_START-va+len(root)]=root
        if index==1:buffer[HELPER-va:HELPER-va+len(helper)]=helper
        if index==2:struct.pack_into('<QQ',buffer,PHYS_AVAIL-va,lo,hi)
        region=dict(pa=pa,va=va,size=size,name=f'fixture-{index}',readonly=execute)
        if index==3:region['owner']='observed-native-vm-boot-selection'
        memory.pmap_regions.append(region);memory.buffers.append(buffer)
    before=state(**controls,rip=VM_FREE_START,rbx=lo,r15=hi,r13=PHYS_AVAIL,r14=0,
                 rsp=STACK+0x3f00,rbp=0x1122334455667788,cs=32)
    memory.native_access_state=before
    return memory,before


class NativeVmFreePagesTests(unittest.TestCase):
    def test_chunk_execution_checks_every_boundary_and_never_writes_guest(self):
        helper=bytes.fromhex('554889e548b8')+struct.pack('<Q',ARRAY)+bytes.fromhex('48ff005dc3')
        memory,before=setup(129,helper_code=helper)
        prediction=model_native_vm_freepages(memory,before,{})
        prediction['entry']=before
        for corrupt in ('none','mov','boundary'):
            class Remote:
                index=0;stepping=False;commands=[]
                def command(self,command):
                    self.commands.append(command)
                    if command in ('s','c'):
                        self.stepping=command=='s'
                        if command=='c':self.index+=1
                        return 'T05'
                    self_outer.assertTrue(command.startswith(('Z1,','z1,')))
                    return 'OK'
                def architectural_registers(self):
                    if self.stepping:
                        previous=before if self.index==0 else prediction['boundaries'][self.index-1]['after']
                        result=dict(previous,rsi=previous['rbx'],rip=VM_FREE_START+3)
                        if corrupt=='mov':result['rax']^=1
                    else:
                        result=dict(prediction['boundaries'][self.index-1]['after'])
                        if corrupt=='boundary':result['rax']^=1
                    return result
            self_outer=self;remote=Remote()
            if corrupt!='none':
                with self.assertRaisesRegex(ValueError,'differs'):execute_vm_free_chunk(remote,prediction,{VM_FREE_START,VM_FREE_END})
            else:
                stop,after,observations=execute_vm_free_chunk(remote,prediction,{VM_FREE_START,VM_FREE_END})
                self.assertEqual(after,prediction['after']);self.assertEqual(len(observations),128)
                self.assertEqual(remote.commands.count('s'),128);self.assertEqual(remote.commands.count('c'),128)

    def test_large_range_is_chunked_without_changing_guest_limit(self):
        # Each record increments within ARRAY; use a crossing-safe constant helper
        # so even 124152 physical pages require only the fixture's existing page.
        helper=bytes.fromhex('554889e548b8')+struct.pack('<Q',ARRAY)+bytes.fromhex('48ff005dc3')
        for pages in (129,16216,124152):
            memory,before=setup(pages,helper_code=helper)
            original=copy.deepcopy((memory.buffers,memory.stack_buffer))
            result=model_native_vm_freepages(memory,before,{})
            self.assertIsNotNone(result)
            self.assertEqual(result['chunk']['pages'],128)
            self.assertEqual(result['chunk']['remaining_pages'],pages-128)
            self.assertEqual(result['target'],VM_FREE_START)
            self.assertEqual(result['after']['r15'],before['r15'])
            self.assertEqual(result['after']['rbx'],before['rbx']+128*0x4000)
            self.assertEqual((memory.buffers,memory.stack_buffer),original)
        # Continue from a validated cursor without rewriting PHYS_AVAIL or r15.
        memory,before=setup(129,helper_code=helper)
        first=model_native_vm_freepages(memory,before,{})
        last=model_native_vm_freepages(first['memory'],first['after'],{})
        self.assertEqual(last['chunk']['pages'],1)
        self.assertEqual(last['target'],VM_FREE_END)
        self.assertEqual(last['after']['rbx'],before['r15'])
        self.assertEqual(int.from_bytes(last['memory'].read(ARRAY,8),'little'),129)

    def test_cache_rejects_two_virtual_views_of_one_physical_page(self):
        from ps5lab.paging_harness import diagnose
        from ps5lab.native_cr3_lab import physical_regions
        alias=ARRAY+0x10000
        helper=(bytes.fromhex('554889e548b8')+struct.pack('<Q',ARRAY)+bytes.fromhex('48c7000100000048b8')+
                struct.pack('<Q',alias)+bytes.fromhex('488b085dc3'))
        memory,before=setup(1,[(alias,0x1300000,4096,False)],helper_code=helper)
        walk=diagnose(physical_regions(memory),before,40,alias,4096,access='write',supervisor_only=True)
        leaf=walk['parts'][0]['walk']['steps'][-1];pa=leaf['entry_physical']
        n=next(n for n,r in enumerate(memory.pmap_regions) if r['pa']<=pa<r['pa']+r['size'])
        struct.pack_into('<Q',memory.buffers[n],pa-memory.pmap_regions[n]['pa'],(leaf['entry']&~0x000ffffffffff000)|0x1100000)
        owner=next(r for r in memory.pmap_regions if r['va']==ARRAY)
        memory.firmware_aliases=[dict(owner,va=alias,size=4096,name='authored-alias',physical_owner=owner['name'])]
        initial=copy.deepcopy((memory.buffers,memory.stack_buffer))
        self.assertIsNone(model_native_vm_freepages(memory,before,{}))
        self.assertEqual(memory.vm_free_model_rejection['reason']['reason'],'native-free-cached-physical-alias')
        self.assertEqual((memory.buffers,memory.stack_buffer),initial)

    def test_original_unlock_helper_and_unobserved_call_fallback(self):
        from ps5lab.globe_entry_probe import KERNEL
        from ps5lab.elf_contract import inspect_elf64
        unlock=0xffffffff806e36a0;end=0xffffffff806e37ba
        segment=next(s for s in inspect_elf64(KERNEL)['program_headers']
                     if s['type']==1 and s['vaddr']<=unlock<end<=s['vaddr']+s['filesz'])
        offset=segment['offset']+unlock-segment['vaddr']
        code=KERNEL.read_bytes()[offset:offset+end-unlock]+b'\x90'*15
        for path in ('normal','scheduler','panic'):
            memory,before=setup(1,[(unlock&-4096,0x1200000,4096,True)])
            # Authored caller, original Sony callee; neither earns Sony credit.
            caller=bytes.fromhex('554889e548bf')+struct.pack('<Q',ARRAY+0x1000)
            caller+=b'\xe8'+struct.pack('<i',unlock-(HELPER+len(caller)+5))+b'\x5d\xc3'+b'\x90'*15
            load=memory.loads[1];memory.data=memory.data[:load['offset']]+caller+code
            load.update(filesz=len(caller),memsz=len(caller))
            helper_buffer=memory.buffers[next(n for n,r in enumerate(memory.pmap_regions) if r['va']==HELPER&-4096)]
            helper_buffer[HELPER&4095:(HELPER&4095)+len(caller)]=caller
            memory.loads.append(dict(vaddr=unlock,offset=load['offset']+len(caller),filesz=len(code),memsz=len(code),flags=5))
            raw=memory.buffers[-1];raw[unlock&4095:(unlock&4095)+len(code)]=code
            buffer=memory.buffers[-2];thread=ARRAY+0x2800
            struct.pack_into('<Q',buffer,0x1000,thread)
            struct.pack_into('<I',buffer,0x1000-12,1)
            struct.pack_into('<Q',buffer,0x2000,thread)
            struct.pack_into('<H',buffer,0x2800+0x10a,0 if path=='panic' else 1)
            if path=='scheduler':buffer[0x2800+0x108]=4
            before['gs_base']=ARRAY+0x2000
            initial=copy.deepcopy((memory.buffers,memory.stack_buffer))
            result=model_native_vm_freepages(memory,before,{})
            self.assertEqual((memory.buffers,memory.stack_buffer),initial)
            if path!='normal':
                self.assertIsNone(result)
                self.assertEqual(memory.vm_free_model_rejection['reason']['reason'],
                                 'unsupported-original-instruction' if path=='scheduler' else 'native-free-helper-outside-contract')
                self.assertEqual(memory.vm_free_model_rejection['rip'],
                                 0xffffffff806e378d if path=='scheduler' else 0xffffffff806e37ba)
                self.assertEqual(memory.vm_free_model_rejection['native_execution_credit'],0)
            else:
                self.assertIsNotNone(result)
                self.assertEqual(result['after']['rsp'],before['rsp'])
                self.assertEqual(result['memory'].read(ARRAY+0x1000,8),struct.pack('<Q',4))
                self.assertEqual(result['memory'].read(thread+0x10a,2),b'\0\0')

    def test_active_page_tables_cannot_be_admitted_as_free_physical_pages(self):
        memory,before=setup();lo=0x400000;hi=lo+0x4000
        struct.pack_into('<QQ',memory.buffers[-2],PHYS_AVAIL&4095,lo,hi)
        changed=dict(before,rbx=lo,r15=hi)
        self.assertIsNone(model_native_vm_freepages(memory,changed,{}))
        reason=memory.vm_free_model_rejection['reason']
        self.assertEqual(reason['reason'],'native-free-active-table-overlap')
        raw=bytearray(0x78);struct.pack_into('<Q',raw,0x30,lo);raw[0x68]=0
        result=audit_free_page_tables([(r['pa'],b) for r,b in zip(memory.pmap_regions,memory.buffers)],before,raw,1)
        self.assertFalse(result['architectural_ownership_consistent'])
        self.assertIn(lo,result['conflicts'][0]['active_table_pages'])
        self.assertFalse(result['guest_fault_observed'])

    def test_nested_calls_stack_and_data_match_scalar_replay(self):
        crossing=(bytes.fromhex('554889e548b8')+struct.pack('<Q',ARRAY+0xffc)+
                  bytes.fromhex('48ba')+struct.pack('<Q',0x8877665544332211)+
                  bytes.fromhex('488910488b0848830001488b105dc3'))
        for pages,helper in ((1,None),(3,None),(3,crossing)):
            memory,before=setup(pages,helper_code=helper);old=copy.deepcopy((memory.buffers,memory.stack_buffer))
            result=model_native_vm_freepages(memory,before,{});self.assertIsNotNone(result)
            scalar=copy.deepcopy(memory);current=dict(before);md=decoder();events=0
            while current['rip']!=VM_FREE_END:
                effect=predict(instruction(md,scalar.loads,scalar.data,current['rip']),current,scalar.read)
                for w in effect['writes']:scalar.write(w['address'],bytes.fromhex(w['bytes_hex']))
                current=effect['after'];events+=1
            self.assertEqual((result['events'],result['after']),(events,current))
            self.assertEqual(result['memory'].buffers,scalar.buffers)
            self.assertEqual(result['memory'].stack_buffer,scalar.stack_buffer)
            self.assertEqual((memory.buffers,memory.stack_buffer),old)
            self.assertFalse(result['stack']['ownership_added'])

    def test_missing_original_stack_contract_and_invalid_cursor_are_rejected(self):
        memory,before=setup();memory.plan['mappings'][0]['role']='arbitrary'
        self.assertIsNone(model_native_vm_freepages(memory,before,{}))
        self.assertEqual(memory.vm_free_model_rejection['native_execution_credit'],0)
        memory,before=setup();memory.plan['native_vm_freepages_batch']=False
        self.assertIsNone(model_native_vm_freepages(memory,before,{}))
        memory,before=setup()
        self.assertIsNone(model_native_vm_freepages(memory,dict(before,rbx=before['rbx']+1),{}))
        self.assertIsNone(model_native_vm_freepages(memory,dict(before,rbx=before['r15']),{}))
        memory.plan['physical_reservations']=[]
        with self.assertRaisesRegex(ValueError,'exclusive reserved'):native_batch_stack(memory,before)

    def test_stack_postimage_is_verified_and_unexplained_bytes_rejected(self):
        for corrupt in (False,True):
            memory,before=setup();prediction=model_native_vm_freepages(memory,before,{})
            self.assertIsNotNone(prediction);actual=copy.deepcopy(prediction['memory'].buffers)
            stack_after=bytearray(prediction['memory'].stack_buffer)
            if corrupt:stack_after[0x20]^=1
            class Session:
                executed=False
                def qmp(self,command,args=None):
                    if command=='query-replay':return dict(icount=prediction['events'] if self.executed else 0)
                    if command!='pmemsave':raise AssertionError(command)
                    if args['val']==STACK_PA:raw=stack_after if self.executed else memory.stack_buffer
                    else:
                        n=next(n for n,r in enumerate(memory.pmap_regions) if r['pa']==args['val'])
                        raw=actual[n] if self.executed else memory.buffers[n]
                    Path(args['filename']).write_bytes(raw);return {}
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
                args=(Remote(),session,Path(directory),before,instruction(decoder(),memory.loads,memory.data,before['rip']),
                      dict(idt_base=0x60000,idt_limit=4095),memory)
                if corrupt:
                    with self.assertRaisesRegex(ValueError,'stack postimage'):observe_batch(*args)
                else:
                    result=observe_batch(*args);self.assertIn('stack_snapshot',result['item'])
                    self.assertEqual(memory.stack_buffer,stack_after)
