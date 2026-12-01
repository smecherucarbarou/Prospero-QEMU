"""Independent boundary examples and negative controls for Globe evidence."""
import copy
import json
from pathlib import Path
import struct
import unittest

from ps5lab.globe_layout import covered, relocation_geometry, pointer_correspondence, prefix_plan
from ps5lab.globe_prefix_probe import admitted_rows, expectation, validate_steps


BASE=0xffffffff80000000


def fixture():
    return dict(program_headers=[dict(type=1,vaddr=BASE,filesz=0x1000,memsz=0x2001)],
        relocations=[dict(type=8,symbol=0,target=BASE+0x1ff9,addend=BASE+0x100),
                     dict(type=8,symbol=0,target=BASE+0x2001,addend=BASE+0x5000),
                     dict(type=8,symbol=0,target=BASE+0x3000,addend=BASE+0x101)])


class GeometryTests(unittest.TestCase):
    def test_partial_qword_and_page_rounding_do_not_recover_initializers(self):
        c=fixture();r=relocation_geometry(c)
        self.assertEqual(r['outside_count'],2)
        self.assertEqual(r['minimum_extra_write_bytes'],0x1007)
        self.assertEqual(r['still_outside_after_4k_rounding'],1)
        self.assertEqual(r['outside_pointer_addends'],1)
        self.assertFalse(r['size_extension_is_complete_repair'])
        self.assertEqual(c['program_headers'][0]['memsz'],0x2001)

    def test_outside_hole_is_not_described_as_tail_extension(self):
        c=fixture();c['program_headers'].append(dict(type=1,vaddr=BASE+0x4000,filesz=0x100,memsz=0x100))
        self.assertFalse(relocation_geometry(c)['all_outside_at_or_after_declared_end'])

    def test_wrapping_and_symbol_relocations_rejected(self):
        for key,value in (('target',(1<<64)-4),('symbol',1),('type',1)):
            c=fixture();c['relocations'][0][key]=value
            with self.assertRaises(ValueError):relocation_geometry(c)

    def test_file_backing_distinct_from_bss_and_zero_sized_claims(self):
        ls=fixture()['program_headers']
        self.assertTrue(covered(ls,BASE+0x1000))
        self.assertFalse(covered(ls,BASE+0x1000,file_backed=True))
        self.assertFalse(covered(ls,BASE,0))
        self.assertFalse(covered(ls,(1<<64)-4,8))

    def test_slide_votes_exclude_zero_and_minus_one(self):
        data=bytearray(64);rs=[]
        for i,v in enumerate((BASE+0x12340,BASE+0x12350,0,(1<<64)-1)):
            struct.pack_into('<Q',data,i*8,v)
            rs.append(dict(target=BASE+i*8,addend=BASE+0x340+i*16))
        self.assertEqual(pointer_correspondence(data,rs,BASE,0),[dict(slide=0x12000,count=2)])
        self.assertEqual(pointer_correspondence(data,rs,BASE,-0x1000),[])

    def test_lab_prefix_rejects_invalid_stack_or_nonfile_code(self):
        rows=admitted_rows()
        c=dict(program_headers=[dict(type=1,vaddr=BASE,filesz=0x1000000,memsz=0x5000000)],relocations=[])
        p=prefix_plan(c,rows[:9],rows[9:])
        self.assertEqual(p['admitted_instruction_count'],28)
        self.assertFalse(p['sony_argument_values_authenticated'])
        for top in (0x70000,0x70fff,0x71000):
            with self.assertRaises(ValueError):prefix_plan(c,rows[:9],rows[9:],stack_top=top)
        c['program_headers'][0]['filesz']=0x100
        with self.assertRaises(ValueError):prefix_plan(c,rows[:9],rows[9:])

    def test_call_and_bss_effect_oracle_uses_original_return_and_sizes(self):
        before=dict(rip=0xffffffff8045029f,rsp=0xffffffff83631030)
        updates,store,_=expectation(8,before,{})
        self.assertEqual(updates,dict(rip=0xffffffff80bc9030,rsp=0xffffffff83631028))
        self.assertEqual(store['bytes_hex'],'a4024580ffffffff')
        before=dict(rip=0xffffffff80bc9064)
        _,store,_=expectation(21,before,{})
        self.assertEqual(store,dict(address=0xffffffff8446d228,bytes_hex='01000000'))


class ObservedPrefixTests(unittest.TestCase):
    """Operate on saved evidence, never launch/retry the kernel as a test."""
    def test_observed_trace_rejects_missing_steps_opcode_register_and_store_forgery(self):
        path=Path(__file__).resolve().parents[1]/'evidence/globe700-prefix/report.json'
        if not path.exists():
            # Before execution, ensure partial evidence is refused rather than
            # treating a not-yet-created trace as successful initialization.
            with self.assertRaises(ValueError):validate_steps([],{})
            return
        r=json.loads(path.read_text());steps=r['steps'];plan=r['handoff']['plan']
        self.assertTrue(validate_steps(steps,plan))
        bad=copy.deepcopy(steps);bad.pop()
        with self.assertRaises(ValueError):validate_steps(bad,plan)
        for index,key,value in ((4,'bytes_hex','90'),(27,'memory_after',dict(address=0xffffffff8446d230,bytes_hex='00'*8))):
            bad=copy.deepcopy(steps);bad[index][key]=value
            with self.assertRaises(ValueError):validate_steps(bad,plan)
        bad=copy.deepcopy(steps);bad[8]['after']['rsp']+=8
        with self.assertRaises(ValueError):validate_steps(bad,plan)
        bad=copy.deepcopy(steps);bad[-1]['after']['gs_base']=0x1234
        with self.assertRaises(ValueError):validate_steps(bad,plan)
        bad=copy.deepcopy(steps);bad[25]['after']['eflags']^=0x40
        with self.assertRaises(ValueError):validate_steps(bad,plan)


if __name__=='__main__':unittest.main()
