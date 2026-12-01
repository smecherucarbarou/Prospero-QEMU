"""Adversarial contract inputs; no binary fixtures or emulator required."""
import copy
import unittest

from ps5lab.boot_contract import compare_contract


def requirement(name='mapping',expected=True,operation='equals',**extra):
    result=dict(id=name,observation=extra.pop('observation',name),expected=expected,
                operation=operation,phase='entry',classification='original_code',
                evidence=['original instruction at entry'])
    result.update(extra)
    return result


def fact(value=True,**extra):
    result=dict(value=value,phase='entry',known=True,classification='synthetic_loader',
                evidence=['measured capture'])
    result.update(extra)
    return result


class BootContractTests(unittest.TestCase):
    def compare(self,requirements=None,observations=None):
        return compare_contract(requirements or [requirement()],observations if observations is not None else {'mapping':fact()})

    def test_unknown_does_not_become_bug_or_automatic_fix(self):
        r=self.compare(observations={'mapping':fact(None,known=False,classification='unknown')})
        self.assertEqual(r['counts']['unknown'],1)
        self.assertFalse(r['unknown_is_confirmed_bug']);self.assertFalse(r['automatic_fix_authorized'])

    def test_missing_observation_is_distinct_from_unknown(self):
        r=self.compare(observations={});self.assertEqual(r['counts']['missing'],1)

    def test_proven_mapping_mismatch(self):
        self.assertEqual(self.compare(observations={'mapping':fact(False)})['counts']['mismatch'],1)

    def test_original_runtime_value_cannot_satisfy_entry(self):
        r=self.compare(observations={'mapping':fact(phase='runtime',classification='original_artifact')})
        self.assertEqual(r['counts']['contradiction'],1)

    def test_unknown_lifetime_is_not_a_match(self):
        self.assertEqual(self.compare(observations={'mapping':fact(phase='unknown')})['counts']['unknown'],1)

    def test_knowledge_boolean_is_explicit(self):
        for value in (None,0,1,'true'):
            with self.subTest(value=value),self.assertRaises(ValueError):
                self.compare(observations={'mapping':fact(known=value)})

    def test_known_requires_value_and_nonunknown_evidence(self):
        for update in ({'value':None},{'evidence':[]},{'classification':'unknown'}):
            with self.subTest(update=update),self.assertRaises(ValueError):
                self.compare(observations={'mapping':fact(**update)})

    def test_synthetic_hardware_cannot_define_original_requirement(self):
        r=requirement();r['classification']='synthetic_hardware'
        with self.assertRaises(ValueError):self.compare([r])

    def test_conflicting_equalities_are_not_selected_by_order(self):
        requirements=[requirement('a',observation='mapping'),requirement('b',False,observation='mapping')]
        r=self.compare(requirements)
        self.assertEqual(r['counts']['contradiction'],2)
        self.assertEqual(r,self.compare(list(reversed(requirements))))

    def test_masks_and_minimums_can_be_compatible(self):
        requirements=[requirement('a',1,'minimum',observation='mapping'),
            requirement('b',2,'minimum',observation='mapping'),
            requirement('c',4,'mask_contains',observation='mapping'),
            requirement('d',8,'mask_contains',observation='mapping')]
        self.assertEqual(self.compare(requirements,{'mapping':fact(15)})['counts']['matched'],4)

    def test_cross_operation_contradiction(self):
        for operation,value in (('minimum',5),('mask_contains',8)):
            requirements=[requirement('a',4,observation='mapping'),requirement('b',value,operation,observation='mapping')]
            self.assertEqual(self.compare(requirements,{'mapping':fact(4)})['counts']['contradiction'],2)

    def test_boolean_is_not_integer_match(self):
        self.assertEqual(self.compare(observations={'mapping':fact(1)})['counts']['mismatch'],1)
        with self.assertRaises(ValueError):self.compare([requirement(expected=True,operation='minimum')])

    def test_missing_mask_bits_and_minimum(self):
        for operation,expected,value in (('mask_contains',0x20,0x10),('minimum',10,9)):
            self.assertEqual(self.compare([requirement(expected=expected,operation=operation)],{'mapping':fact(value)})['counts']['mismatch'],1)

    def test_duplicate_ids_rejected(self):
        with self.assertRaises(ValueError):self.compare([requirement(),requirement()])

    def test_no_input_mutation_and_deterministic_output(self):
        requirements=[requirement('b',False,observation='mapping'),requirement('a',observation='mapping')]
        observations={'mapping':fact()};original=copy.deepcopy((requirements,observations))
        first=self.compare(requirements,observations);second=self.compare(requirements,observations)
        self.assertEqual((requirements,observations),original);self.assertEqual(first,second)

    def test_evidence_obligations_do_not_masquerade_as_abi(self):
        requirements=[requirement(),requirement('owner',scope='evidence_obligation',classification='static_inference')]
        observations={'mapping':fact(),'owner':fact(None,known=False,classification='unknown')}
        r=self.compare(requirements,observations)
        self.assertTrue(r['all_preconditions_demonstrated']);self.assertFalse(r['automatic_fix_authorized'])
        self.assertEqual(r['requirements'][1]['scope'],'evidence_obligation')

    def test_empty_input_does_not_authenticate_a_handoff(self):
        self.assertFalse(compare_contract([],{})['all_preconditions_demonstrated'])


if __name__=='__main__':unittest.main()
