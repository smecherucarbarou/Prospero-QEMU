import struct
import unittest

from ps5lab.sony_sysinit import parse_sysinit,native_sort


class SysinitTests(unittest.TestCase):
    def test_sort_batch_endpoint_and_event_count_match_original_instruction_effects(self):
        from types import SimpleNamespace
        from ps5lab.elf_contract import inspect_elf64,file_offset
        from ps5lab.globe_entry_probe import KERNEL
        from ps5lab.globe_handoff_probe import decoder
        from ps5lab.pmap_batch import sysinit_sort_effect,model_native_sysinit_sort,SYSINIT_SORT_START,SYSINIT_SORT_END
        from ps5lab.x86_effects import predict
        from test_globe_handoff import state
        self.assertIsNone(model_native_sysinit_sort(SimpleNamespace(plan={}),{},{}))
        raw=KERNEL.read_bytes();loads=[s for s in inspect_elf64(KERNEL)['program_headers'] if s['type']==1]
        off=file_offset(loads,SYSINIT_SORT_START,SYSINIT_SORT_END-SYSINIT_SORT_START)
        code={i.address:i for i in decoder().disasm(raw[off:off+SYSINIT_SORT_END-SYSINIT_SORT_START],SYSINIT_SORT_START)}
        for keys in ([(1,0),(2,0)],[(3,0),(1,0)],[(2,1),(2,1),(1,1)],
                     [(0xffffffff,0xffffffff),(2,4),(2,1),(0,0),(2,1)]):
            base=0x10000;values={};rows=[]
            def put(at,data):values.update({at+n:v for n,v in enumerate(data)})
            def read(at,n):return bytes(values[at+j] for j in range(n))
            for n,(sub,order) in enumerate(keys):
                ptr=0x20000+n*40;put(base+n*8,ptr.to_bytes(8,'little'));put(ptr,struct.pack('<II',sub,order))
                rows.append(dict(descriptor=ptr,subsystem=sub,order=order))
            before=state(rip=SYSINIT_SORT_START,r12=base,rbx=base+len(keys)*8,eflags=0x8d7)
            expected=sysinit_sort_effect(before,rows,code[0xffffffff8074c123])
            actual=dict(before);events=0
            while actual['rip']!=SYSINIT_SORT_END:
                effect=predict(code[actual['rip']],actual,read)
                for w in effect['writes']:put(w['address'],bytes.fromhex(w['bytes_hex']))
                actual=effect['after'];events+=1
                self.assertLess(events,10000)
            self.assertEqual(actual,expected['after']);self.assertEqual(events,expected['events'])
            self.assertEqual([int.from_bytes(read(base+n*8,8),'little') for n in range(len(keys))],
                             [r['descriptor'] for r in expected['ordered']])

    def memory(self):
        data=bytearray(0x200)
        struct.pack_into('<2Q',data,0,0x1100,0x1140)
        struct.pack_into('<II4Q',data,0x100,10,3,0x9000,0x1234,0,0)
        struct.pack_into('<II4Q',data,0x140,5,2,0,0xdead,0x9010,0xbeef)
        def read(at,n):
            off=at-0x1000
            if off<0 or off+n>len(data):raise ValueError('fixture unmapped')
            return bytes(data[off:off+n])
        return data,read

    def test_native_alternate_callback_and_argument_offsets(self):
        _,read=self.memory();rows=parse_sysinit(read,lambda a:0x9000<=a<0x9020,0x1000,0x1010)
        self.assertEqual((rows[1]['function'],rows[1]['argument']),(0x9010,0xbeef))
        self.assertEqual(rows[1]['callback_kind'],'alternate')
        self.assertFalse(rows[0]['executed'])

    def test_null_callback_not_accepted_as_initialized_subsystem(self):
        d,read=self.memory();struct.pack_into('<Q',d,0x158,0)
        with self.assertRaises(ValueError):parse_sysinit(read,lambda a:True,0x1000,0x1010)
        rows=parse_sysinit(read,lambda a:True,0x1000,0x1010,strict=False)
        self.assertFalse(rows[1]['callback_valid'])

    def test_dummy_subsystem_skipped_and_all_array_bounds_checked(self):
        d,read=self.memory();struct.pack_into('<II4Q',d,0x140,0,0,0,0,0,0)
        rows=parse_sysinit(read,lambda a:True,0x1000,0x1010)
        self.assertTrue(rows[1]['native_subsystem_skip'])
        for start,end in ((0x1001,0x1010),(0x1000,0x1000),(0x1000,0x1000+8193*8)):
            with self.assertRaises(ValueError):parse_sysinit(read,lambda a:True,start,end)

    def test_exact_exchange_order_can_change_equal_key_order(self):
        rows=[dict(ordinal=0,subsystem=2,order=1),dict(ordinal=1,subsystem=2,order=1),dict(ordinal=2,subsystem=1,order=1)]
        self.assertEqual([r['ordinal'] for r in native_sort(rows)],[2,1,0])
        self.assertEqual([r['ordinal'] for r in rows],[0,1,2])
