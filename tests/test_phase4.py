import unittest
import json
from ps5lab.boot import ROOT, BootInputError, analyze_boot, validate_profile
from ps5lab.input_evidence import assess_capture


class EvidenceTests(unittest.TestCase):
    @staticmethod
    def event(buttons=(),sticks=(0.,0.,0.,0.),triggers=(0.,0.),kind="state"):
        return {"kind":kind,"state":{"connected":kind!="disconnected","buttons":list(buttons),
            "left_stick":sticks[:2],"right_stick":sticks[2:],"triggers":triggers}}

    def test_physical_attempt_and_detection_are_not_input_or_guest_support(self):
        empty=assess_capture({"physical_polled":True},[])
        self.assertTrue(empty["physical_attempt_recorded"]);self.assertFalse(empty["xinput_detection_in_capture"])
        neutral=assess_capture({"physical_polled":True},[self.event(kind="connected")])
        self.assertTrue(neutral["xinput_detection_in_capture"]);self.assertFalse(neutral["actual_input_observed"])
        self.assertFalse(neutral["ps5_guest_device_emulation_verified"])

    def test_partial_controls_cannot_pass_full_coverage(self):
        events=[self.event(["south"],(-1.,0.,0.,0.),(1.,0.)),self.event(),self.event(kind="disconnected"),self.event(kind="connected")]
        report=assess_capture({"physical_polled":True},events)
        self.assertTrue(report["controls_verified"]["south"]);self.assertTrue(report["actual_input_observed"])
        self.assertFalse(report["full_control_coverage"]);self.assertFalse(report["controls_verified"]["left_x"])
        self.assertTrue(report["reconnect_observed"]);self.assertFalse(report["controls_verified"]["independent_triggers"])

    def test_invalid_capture_axes_and_names_are_errors(self):
        with self.assertRaises(ValueError):assess_capture({},[self.event(sticks=(float("nan"),0,0,0))])
        with self.assertRaises(ValueError):assess_capture({},[self.event(["made_up"])])

    def test_first_fault_keeps_gs_and_noncanonical_pointer_for_root_cause(self):
        trace="0: v=0d e=0000 i=0 cpl=0 IP=0008:ffffffff80001000\nRAX=0000800000000000 RCX=0000000000000100\nGS =0010 0000000000000000 ffffffff\nCR2=0000000000000000\n"
        fault=analyze_boot("",trace,0,None)["first_fault"]
        self.assertEqual(fault["registers"]["rax"],0x0000800000000000);self.assertEqual(fault["gs_base"],0)

    def test_new_alias_tables_cannot_overlap_handoff_or_accept_ambiguous_workload(self):
        p=json.loads((ROOT/"configs/boot/lab-dmap.json").read_text())
        p["memory"]["info_phys"]="0x89000" # formerly outside the nine-page table reservation
        with self.assertRaisesRegex(BootInputError,"Overlapping"):validate_profile(p)
        p["memory"]["info_phys"]="0x90000";p["workload"]["fault_op"]=True
        with self.assertRaises(BootInputError):validate_profile(p)
