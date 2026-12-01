"""Scope and measured-policy guards for the separate Sony CPUID enable service."""
import copy
from types import SimpleNamespace
import unittest
from ps5lab.experimental_hv.sony_cpuid_hle import SonyCpuidHle,validate_policy,LEAVES
from ps5lab.experimental_hv.services import Registry
from ps5lab.x86_effects import Dependency


class SonyCpuidTests(unittest.TestCase):
    def test_registry_requires_distinct_opt_in(self):
        h=SonyCpuidHle();spec,handler=h.registry.bindings[31]
        for registry in (Registry(),Registry(sony_tmr=True)):
            with self.assertRaises(ValueError):registry.register(spec,handler)
        self.assertEqual(spec.inputs,('rax',))
        self.assertIsNone(h.apply(None,None,dict(rip=0xffffffff80dc24df),None,None,None))
        with self.assertRaises(Dependency):h.dispatch(SimpleNamespace(registers=dict(rax=31)),None)

    def test_identity_policy_is_bound_to_measurement_and_feature_reporting_remains_native(self):
        system=dict(_cpuid={(leaf,0):(n,2,3,4) for n,leaf in enumerate(LEAVES)})
        policy=dict(policy='measured-qemu-identity-v1',rows=[[leaf,*system['_cpuid'][(leaf,0)]] for leaf in LEAVES])
        validate_policy(policy,system)
        # Leaf 1 feature/topology registers are not frozen by this provider.
        changed=copy.deepcopy(policy);changed['rows'][1][2:]=[9,10,11];validate_policy(changed,system)
        for n in (0,1,2,3,4,5):
            bad=copy.deepcopy(policy);bad['rows'][n][1]^=1
            with self.subTest(row=n),self.assertRaises(Dependency):validate_policy(bad,system)

    def test_policy_rejects_missing_rows_or_unknown_model(self):
        for policy in (dict(policy='unknown',rows=[]),dict(policy='measured-qemu-identity-v1',rows=[])):
            with self.assertRaises(Dependency):validate_policy(policy,{})
