import json
from pathlib import Path
import tempfile
import tracemalloc
import unittest
from ps5lab.harness import write_json
from ps5lab.journal import JsonJournal,journal_to_json


class JsonJournalTests(unittest.TestCase):
    def test_array_bytes_indices_slices_reverse_and_immediate_edits(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory); journal=JsonJournal(path/'events.jsonl')
            data=[{'i':1},None,False,{'unicode':'ș\n"','v':[1,2,3]}]
            for item in data:journal.append(item)
            data[-1]['finalized']=True
            self.assertEqual(len(journal),4)
            self.assertEqual(list(journal),data)
            self.assertEqual(list(reversed(journal)),data[::-1])
            self.assertEqual(journal[-1],data[-1])
            self.assertEqual(journal[1:3],data[1:3])
            self.assertEqual(journal[::-1][1:],data[::-1][1:])
            self.assertEqual(list(reversed(journal[1:])),data[:0:-1])
            with self.assertRaises(IndexError):journal[4]
            write_json(path/'report.json',{'steps':journal,'count':4})
            expected=path/'expected';expected.write_text(json.dumps({'steps':data,'count':4},indent=2)+'\n',encoding='utf-8')
            self.assertEqual((path/'report.json').read_bytes(),expected.read_bytes())
            journal.write_json(path/'array.json')
            journal_to_json(journal.path,path/'recovered.json')
            self.assertEqual((path/'array.json').read_bytes(),(path/'recovered.json').read_bytes())
            with self.assertRaises(RuntimeError):journal.append({})

    def test_recording_memory_is_bounded_and_bad_recovery_preserves_destination(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory); journal=JsonJournal(path/'events.jsonl')
            tracemalloc.start()
            try:
                for index in range(512):journal.append({'i':index,'payload':'x'*65536})
                journal.close()
                self.assertLess(tracemalloc.get_traced_memory()[1],2<<20)
            finally:tracemalloc.stop()
            self.assertEqual(journal[-1]['i'],511)
            target=path/'target';target.write_bytes(b'old')
            with journal.path.open('ab') as output:output.write(b'{"torn":')
            with self.assertRaises(ValueError):journal_to_json(journal.path,target)
            self.assertEqual(target.read_bytes(),b'old')

    def test_empty_journal_needs_no_file(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory); journal=JsonJournal(path/'empty.jsonl')
            journal.write_json(path/'empty.json')
            self.assertEqual(json.loads((path/'empty.json').read_text()),[])
            self.assertEqual(list(journal),[])
