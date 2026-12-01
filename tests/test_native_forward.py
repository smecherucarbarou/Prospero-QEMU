import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from ps5lab.journal import JsonJournal,JournalChain
from ps5lab.harness import write_json
from ps5lab.observer_checkpoint import save_observer,load_observer
from ps5lab.pmap_batch import model_native_invlpg,INVLPG_LOOPS
from ps5lab.pmap_batch import difference
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict
from test_native_vm_freepages import setup,HELPER,ARRAY
from ps5lab.native_window import model_native_window
import struct
from ps5lab.snapshot_store import compact_batch,snapshot_bytes,snapshot_sha256
import hashlib


class NativeForwardTests(unittest.TestCase):
    def test_sparse_image_diff_keeps_original_run_encoding(self):
        import random
        def reference(address,before,after):
            rows=[];start=None
            for n,(a,b) in enumerate(zip(before,after)):
                if a!=b and start is None:start=n
                if start is not None and (a==b or n-start==4096):
                    rows.append(dict(address=address+start,bytes_hex=after[start:n].hex()));start=n if a!=b else None
            if start is not None:rows.append(dict(address=address+start,bytes_hex=after[start:].hex()))
            return rows
        rng=random.Random(16)
        for size in (0,1,4095,4096,4097,25000):
            before=bytes(size)
            for dense in (False,True):
                after=bytearray(before)
                for n in range(size):
                    if dense or rng.randrange(1000)==0:after[n]=1
                self.assertEqual(difference(0x1000,before,after),reference(0x1000,before,after))
        with self.assertRaises(ValueError):difference(0,b'a',b'')

    def test_native_integer_window_matches_scalar_writes_and_registers(self):
        helper=(bytes.fromhex('48b8')+struct.pack('<Q',ARRAY)+bytes.fromhex('b92800000048ff0048ffc975f8')+b'\x90'*20+b'\xc3')
        memory,before=setup(1,helper_code=helper);before=dict(before,rip=HELPER)
        memory.plan['native_window_batches']=True
        memory.native_window_visits={HELPER:2}
        old=copy.deepcopy((memory.buffers,memory.stack_buffer))
        result=model_native_window(memory,before,{},limit=100)
        self.assertIsNotNone(result);self.assertEqual(result['events'],100)
        scalar=copy.deepcopy(memory);state=dict(before);md=decoder()
        for _ in range(100):
            effect=predict(instruction(md,scalar.loads,scalar.data,state['rip']),state,scalar.read)
            for write in effect['writes']:scalar.write(write['address'],bytes.fromhex(write['bytes_hex']))
            state=effect['after']
        self.assertEqual(result['after'],state);self.assertEqual(result['memory'].buffers,scalar.buffers)
        self.assertEqual((memory.buffers,memory.stack_buffer),old)
        self.assertIsNone(model_native_window(memory,dict(before,eflags=0x202),{}))

    def test_snapshot_compaction_preserves_bytes_deduplicates_and_rejects_originals(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);run=root/'new-run';run.mkdir();cache={};raw=b'guest-state'*10000
            digest=hashlib.sha256(raw).hexdigest();paths=[]
            for name in ('pmap-batch-00-before.bin','pmap-batch-00-after.bin'):
                p=run/name;p.write_bytes(raw);paths.append(p)
            item=dict(rw_snapshots=[],pmap_before=[dict(path=str(paths[0]),sha256=digest)],
                      pmap_after=[dict(path=str(paths[1]),sha256=digest)])
            compact_batch(item,run,cache)
            self.assertFalse(any(p.exists() for p in paths))
            before=item['pmap_before'][0]['path'];self.assertEqual(before,item['pmap_after'][0]['path'])
            self.assertEqual(snapshot_bytes(before),raw);self.assertEqual(snapshot_sha256(before),digest)
            original=root/'original';original.write_bytes(raw)
            item['pmap_before'][0]['path']=str(original)
            with self.assertRaisesRegex(ValueError,'original or foreign'):compact_batch(item,run,cache)
            self.assertEqual(original.read_bytes(),raw)
    def test_journal_resume_preserves_previous_records_and_json(self):
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);first=JsonJournal(p/'first');first.append({'i':1});first.close()
            original=first.path.read_bytes()
            chain=JournalChain([(str(first.path),1)],p/'second');chain.append({'i':2});chain.close()
            chain2=JournalChain(chain.sources(),p/'third');chain2.append({'i':3})
            write_json(p/'report',dict(steps=chain2));chain2.close()
            self.assertEqual(json.loads((p/'report').read_text())['steps'],[{'i':1},{'i':2},{'i':3}])
            self.assertEqual(list(reversed(chain2)),[{'i':3},{'i':2},{'i':1}])
            self.assertEqual(chain2[-2:], [{'i':2},{'i':3}]);self.assertEqual(first.path.read_bytes(),original)

    def test_corrupt_observer_is_rejected_before_unpickling(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'state.pickle'
            payload={'kernel_sha256':'kernel','registers':{'rip':123},'buffer':bytearray(b'ram')}
            receipt=save_observer(path,payload,{'sha256':'vm'})
            actual,vm=load_observer(path.with_suffix('.json'),'kernel')
            self.assertEqual(actual,payload);self.assertEqual(vm,{'sha256':'vm'})
            path.write_bytes(b'corrupt')
            with patch('ps5lab.observer_checkpoint.pickle.load',side_effect=AssertionError('untrusted pickle')):
                with self.assertRaisesRegex(ValueError,'digest'):load_observer(path.with_suffix('.json'),'kernel')

    def test_invlpg_closed_form_matches_original_scalar_register_effects(self):
        codes={0xffffffff80aa5340:bytes.fromhex('0f01384805001000004c39f872f2'),
               0xffffffff80aa5360:bytes.fromhex('0f01394881c1001000004c39f972f1')}
        for pc,(register,end) in INVLPG_LOOPS.items():
            for pages in (1,7,4096):
                memory,before=setup(1,[(pc&-4096,0x1300000,4096,True)])
                raw=codes[pc]+b'\x90'*15;offset=len(memory.data);memory.data+=raw
                memory.loads.append(dict(vaddr=pc,offset=offset,filesz=len(raw),memsz=len(raw),flags=5))
                memory.buffers[-1][pc&4095:(pc&4095)+len(raw)]=raw
                memory.plan['native_invlpg_batch']=True
                before.update(rip=pc,r15=0xffff800000000000+4096*pages,**{register:0xffff800000000000})
                result=model_native_invlpg(memory,before,{})
                self.assertIsNotNone(result);current=dict(before);md=decoder();count=0
                while current['rip']!=end:
                    effect=predict(instruction(md,memory.loads,memory.data,current['rip']),current,memory.read)
                    self.assertFalse(effect['writes']);current=effect['after'];count+=1
                self.assertEqual(result['after'],current);self.assertEqual(result['events'],count)
                self.assertEqual(count,4*pages)
