import unittest
from ps5lab.trace import analyze_trace


class TraceTests(unittest.TestCase):
    def test_irq_counts_and_fault_evidence(self):
        report = analyze_trace("Servicing hardware INT=0x40\nServicing hardware INT=0x40\n"
                               "check_exception old: 0xffffffff new 0xd\nTriple fault\n"
                               "titania: TX overrun, new byte rejected\nps5lab-irq: unsupported read 0x14\n")
        self.assertEqual(report["hardware_interrupt_vectors"], {"40": 2})
        self.assertEqual(report["exception_transition_count"], 2)
        self.assertTrue(report["triple_fault"])
        self.assertEqual(report["device_diagnostic_count"], 2)

    def test_empty_log_does_not_supply_boot_milestones(self):
        self.assertEqual(analyze_trace("")["hardware_interrupt_vectors"], {})
