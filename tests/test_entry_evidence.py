import copy
import unittest
from ps5lab.entry_evidence import reconcile,compare_entry_models


def record(value=0x20,mask=(1<<64)-1,source='capture',**kwargs):
    r=dict(field='cr4',width=64,value=value,known_mask=mask,source=source,phase='entry',
        classification='synthetic_loader',evidence=['bounded capture'])
    r.update(kwargs);return r


def req(mask=0x20,expected=0x20,**kwargs):
    r=dict(id='pae',field='cr4',width=64,required_mask=mask,expected=expected,phase='entry',
        classification='static_inference',evidence=['original long-mode entry'])
    r.update(kwargs);return r


class EntryEvidenceTests(unittest.TestCase):
    def status(self,records,requirement=None):
        return compare_entry_models([requirement or req()],{'A':records})['rows'][0]['status']

    def test_partial_register_can_prove_a_known_bit(self):
        self.assertEqual(self.status([record(mask=0xffffffff)]),'matched')

    def test_partial_register_does_not_zero_extend_unknown_bits(self):
        self.assertEqual(self.status([record(mask=0xffffffff)],req(mask=(1<<64)-1)),'unknown_capture')
        r=reconcile([record(mask=0xffffffff)],'cr4',64,'entry')
        self.assertEqual(r['known_mask'],0xffffffff)

    def test_partial_register_can_disprove_known_bit(self):
        self.assertEqual(self.status([record(value=0,mask=0x20)]),'mismatch')

    def test_conflicting_sources_do_not_select_a_winner(self):
        rows=[record(source='one'),record(value=0,source='two')]
        self.assertEqual(self.status(rows),'source_conflict')
        self.assertEqual(compare_entry_models([req()],{'A':rows}),compare_entry_models([req()],{'A':list(reversed(rows))}))

    def test_nonoverlapping_partial_sources_combine(self):
        r=reconcile([record(mask=0x20),record(value=0x100,mask=0x100,source='second')],'cr4',64,'entry')
        self.assertEqual((r['value'],r['known_mask'],r['conflict_mask']),(0x120,0x120,0))

    def test_late_original_artifact_cannot_fill_entry(self):
        self.assertEqual(self.status([record(phase='runtime',classification='original_artifact')]),'unknown_capture')

    def test_unknown_native_requirement_is_not_a_bug(self):
        r=compare_entry_models([req(mask=None,expected=None)],{'A':[record()]})
        self.assertEqual(r['rows'][0]['status'],'unknown_requirement');self.assertFalse(r['automatic_fix_authorized'])

    def test_incomplete_capture_retains_unknown_status(self):
        self.assertEqual(self.status([]),'unknown_capture')
        self.assertEqual(self.status([record(None,0,classification='unknown')]),'unknown_capture')

    def test_invalid_width_mask_provenance_and_unknown_value(self):
        for update in ({'width':32},{'known_mask':-1},{'known_mask':1<<64},{'classification':'unknown'},
                       {'evidence':[]},{'value':None},{'known_mask':0}):
            with self.subTest(update=update),self.assertRaises(ValueError):self.status([record(**update)])

    def test_no_input_mutation_and_duplicate_requirement_rejected(self):
        rows=[record()];requirements=[req()];saved=copy.deepcopy((rows,requirements))
        compare_entry_models(requirements,{'A':rows});self.assertEqual(saved,(rows,requirements))
        with self.assertRaises(ValueError):compare_entry_models([req(),req()],{'A':rows})
