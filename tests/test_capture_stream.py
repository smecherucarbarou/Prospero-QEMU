import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from ps5lab.capture_stream import find_offsets,find_steps
from ps5lab.harness import ROOT,write_json


class BoundedCaptureTests(unittest.TestCase):
    def test_marker_split_boundaries_and_actual_pretty_step_extraction(self):
        records=[dict(rip=n,before={'rip':n},after={'rip':n+1},mode='native-pmap-batch',
                      scan_semantics=dict(kind='vm-free-pages'),icount_before=n,icount_after=n+1) for n in range(3)]
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'report.json';write_json(path,dict(handoff={'x':1},steps=records,final_registers={}))
            with patch('ps5lab.capture_stream.STREAM_CHUNK',7):
                self.assertEqual(list(find_steps(path,b'"kind": "vm-free-pages"')),records)
                self.assertEqual(len(list(find_offsets(path,b'"mode"'))),3)

    def test_chunk_pairs_preserve_every_stop_and_reject_omissions(self):
        spec=importlib.util.spec_from_file_location('chunk_replay_test',ROOT/'scripts/verify-mpbs-lab.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        stops=[dict(stepped={'rip':2},after={'rip':3},step_packet='T05',stop_packet='T05'),
               dict(stepped={'rip':4},after={'rip':5},step_packet='T05',stop_packet='T05')]
        steps=[dict(mode='native-pmap-batch',before={'rip':1},after={'rip':5},execution_stops=stops)]
        pairs=[dict(mode='s' if n%2==0 else 'c',before={'rip':n+1},after={'rip':n+2},
                    start=n*2,end=n*2+1,stop='T05') for n in range(4)]
        self.assertEqual(module.group_execution_pairs(steps,pairs),[
            dict(mode='c',before={'rip':1},after={'rip':5},start=0,end=7,stop='T05')])
        with self.assertRaises((StopIteration,ValueError)):module.group_execution_pairs(steps,pairs[:-1])
        pairs[1]['after']={'rip':0}
        with self.assertRaises(AssertionError):module.group_execution_pairs(steps,pairs)

    def test_legacy_replay_refuses_huge_raw_and_inflated_gzip(self):
        import gzip
        spec=importlib.util.spec_from_file_location('large_replay_guard',ROOT/'scripts/verify-mpbs-lab.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'report.json'
            with path.open('wb') as output:output.truncate((128<<20)+1)
            with patch.object(Path,'read_text',side_effect=AssertionError('whole capture read')):
                with self.assertRaisesRegex(ValueError,'in-memory replay limit'):module.read_json(path)
            path.unlink()
            class Inflated:
                def __enter__(self):return self
                def __exit__(self,*args):pass
                def read(self,size):
                    self_outer.assertEqual(size,(128<<20)+1)
                    return b' ' * size
            self_outer=self
            with patch('gzip.open',return_value=Inflated()):
                with self.assertRaisesRegex(ValueError,'in-memory replay limit'):module.read_json(path)
