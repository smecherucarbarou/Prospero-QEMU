"""Capture allocation checks; authored packets have zero Sony credit."""
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import tracemalloc
import unittest
from unittest.mock import patch
from ps5lab.harness import ROOT,write_json,QmpEvents,QemuSession


def verifier():
    spec=importlib.util.spec_from_file_location('recording_memory_verifier',ROOT/'scripts/verify-mpbs-lab.py')
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    return module


class CaptureRecordingMemoryTests(unittest.TestCase):
    def test_streamed_json_preserves_original_bytes_without_dumps(self):
        data=dict(text='șir\n"quoted"\r\n',values=[0,2**64-1,None,False,1.25],nested=dict(z=2,a=1))
        with tempfile.TemporaryDirectory() as directory:
            expected=Path(directory)/'expected.json';actual=Path(directory)/'actual.json'
            expected.write_text(json.dumps(data,indent=2)+'\n',encoding='utf-8')
            with patch('ps5lab.harness.json.dumps',side_effect=AssertionError('whole JSON allocation')):
                write_json(actual,data)
            self.assertEqual(actual.read_bytes(),expected.read_bytes())

    def test_report_register_sharing_preserves_values_and_transitions(self):
        module=verifier();a=dict(rax=1,rip=0x1000,eflags=2,cr3=0x2000);b=dict(a,rip=0x1003);c=dict(b,rax=9,rip=0x3000)
        data=dict(steps=[dict(before=a,after=b),dict(before=dict(b),after=c)])
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'report.json';path.write_text(json.dumps(data));original=path.read_bytes()
            result=module.read_json(path,share_registers=True)
            self.assertEqual(result,data)
            self.assertIs(result['steps'][0]['after'],result['steps'][1]['before'])
            self.assertIsNot(result['steps'][1]['before'],result['steps'][1]['after'])
            self.assertEqual(path.read_bytes(),original)

    def test_sharing_does_not_reorder_keys_or_change_default_reader(self):
        module=verifier();a=dict(rax=1,rip=0x1000,eflags=2,cr3=0x2000);reverse=dict(reversed(list(a.items())))
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'report.json';path.write_text(json.dumps([a,reverse,a]))
            result=module.read_json(path,share_registers=True)
            self.assertEqual(list(result[1]),list(reverse));self.assertIsNot(result[0],result[1])
            plain=module.read_json(path);self.assertIsNot(plain[0],plain[2])
            path.write_text(json.dumps([a,dict(a,rax=True),dict(a,rax=1.0)]))
            typed=module.read_json(path,share_registers=True)
            self.assertIs(type(typed[1]['rax']),bool);self.assertIs(type(typed[2]['rax']),float)

    def test_raw_register_packets_reproduce_every_decoded_field(self):
        module=verifier();sizes=[8]*17+[4]*7+[8]*9
        raw=b''.join((n+1).to_bytes(size,'little') for n,size in enumerate(sizes)).hex()
        captured=module.CapturedRegisters(raw);expected=module.prior.decode_registers(raw)
        self.assertEqual(captured,expected);self.assertEqual(expected,captured)
        self.assertEqual(captured,module.CapturedRegisters(raw))
        for key,value in expected.items():self.assertEqual(captured[key],value)
        self.assertNotEqual(captured,dict(expected,rip=expected['rip']+1))
        self.assertEqual(captured.packet,raw)

    def test_unused_malformed_register_packets_still_fail_immediately(self):
        module=verifier()
        for packet in ('00','not hex'):
            with self.assertRaises(ValueError):module.CapturedRegisters(packet)


class QmpEventRecordingTests(unittest.TestCase):
    def test_journal_reproduces_original_array_bytes_and_order(self):
        records=[{'QMP':{'capabilities':[]}},
                 {'timestamp':{'seconds':123,'microseconds':456},'event':'STOP'},
                 {'return':{'value':2**64-1,'text':'\u0219ir\n"quoted"','flags':[True,None,1.25]}},
                 {'return':{}}]
        with tempfile.TemporaryDirectory() as directory:
            directory=Path(directory);events=QmpEvents(directory/'events.jsonl')
            for record in records:events.append(record)
            self.assertEqual(len(events),len(records));self.assertEqual(list(events),records)
            expected=directory/'expected.json';expected.write_text(json.dumps(records,indent=2)+'\n',encoding='utf-8')
            for _ in range(2):
                events.write_json(directory/'qmp.json')
                self.assertEqual((directory/'qmp.json').read_bytes(),expected.read_bytes())
            with self.assertRaises(RuntimeError):events.append({'return':{}})

    def test_qmp_dispatch_preserves_unsolicited_events_and_receipt_indices(self):
        records=[{'event':'RESUME'},{'event':'STOP'},{'return':{'value':7}}]
        class Socket:
            def sendall(self,data):self.sent=data
        with tempfile.TemporaryDirectory() as directory:
            session=QemuSession.__new__(QemuSession);session.events=QmpEvents(Path(directory)/'events.jsonl')
            session.sockets={'qmp':Socket()};session.streams={'qmp':io.BytesIO(b''.join(json.dumps(x).encode()+b'\r\n' for x in records))}
            returned=session.qmp('qom-get',{'path':'/authored','property':'value'})
            self.assertEqual(returned,{'value':7});self.assertEqual(len(session.events)-1,2)
            returned['value']=99
            self.assertEqual(list(session.events),records)
            self.assertEqual(json.loads(session.sockets['qmp'].sent),{'execute':'qom-get','arguments':{'path':'/authored','property':'value'}})
            session.events.write_json(Path(directory)/'qmp.json')

    def test_event_backlog_has_bounded_live_recording_memory(self):
        with tempfile.TemporaryDirectory() as directory:
            events=QmpEvents(Path(directory)/'events.jsonl');tracemalloc.start()
            try:
                for index in range(256):events.append({'event':'STOP','index':index,'payload':str(index)+'x'*65536})
                retained,peak=tracemalloc.get_traced_memory()
            finally:tracemalloc.stop()
            self.assertLess(retained,1<<20);self.assertLess(peak,2<<20)
            self.assertEqual(len(events),256)
            for index,item in enumerate(events):
                self.assertEqual(item['index'],index);self.assertEqual(item['payload'],str(index)+'x'*65536)
            events.write_json(Path(directory)/'qmp.json')

    def test_malformed_reply_is_not_recorded_and_empty_history_is_exact(self):
        with tempfile.TemporaryDirectory() as directory:
            session=QemuSession.__new__(QemuSession);session.events=QmpEvents(Path(directory)/'events.jsonl')
            session.streams={'qmp':io.BytesIO(b'not json\n')}
            with self.assertRaises(json.JSONDecodeError):session._qmp_read()
            self.assertEqual(len(session.events),0)
            target=Path(directory)/'qmp.json';session.events.write_json(target)
            expected=Path(directory)/'expected.json';expected.write_text('[]\n',encoding='utf-8')
            self.assertEqual(target.read_bytes(),expected.read_bytes())


if __name__=='__main__':unittest.main()
