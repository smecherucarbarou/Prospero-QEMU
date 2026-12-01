import os
import unittest
from ps5lab.harness import QemuSession, new_run, qemu_path

BASE = 0xFEDC0000


@unittest.skipUnless(os.environ.get("PS5LAB_QEMU"), "custom QEMU required")
class IRQTimerTests(unittest.TestCase):
    def setUp(self):
        self.run = new_run(self._testMethodName)
        self.session = QemuSession(qemu_path(os.environ["PS5LAB_QEMU"]), self.run, [
            "-machine", "pc-i440fx-11.0", "-accel", "qtest", "-m", "256",
            "-nodefaults", "-display", "none", "-nic", "none", "-device", "ps5lab-irq-timer,irq=10",
            "-d", "guest_errors", "-D", "device-errors.log",
        ], qtest=True)
        self.session.__enter__()
        self.addCleanup(self.session.close)
        self.session.qtest("irq_intercept_in ioapic")

    def read(self, offset):
        return int(self.session.qtest(f"readl {BASE + offset:#x}"), 0)

    def write(self, offset, value):
        self.session.qtest(f"writel {BASE + offset:#x} {value:#x}")

    def step(self, ns):
        self.session.qtest(f"clock_step {ns}")

    def irq_events(self):
        return [line for line in self.session.transcript if line.startswith("< IRQ ")]

    def test_ioapic_input_assertion_exact_deadline_and_ack(self):
        self.assertEqual(self.read(0), 0x4C414249)
        self.write(8, 10)
        self.write(12, 3)
        self.step(9999)
        self.assertEqual(self.read(4), 0)
        self.step(1)
        self.assertEqual(self.read(4), 1)
        self.assertIn("< IRQ raise 10", self.irq_events())
        self.write(4, 1)
        self.assertEqual(self.read(4), 0)
        self.assertEqual(self.read(16), 1)
        self.assertIn("< IRQ lower 10", self.irq_events())

    def test_masked_source_latches_then_asserts_when_enabled(self):
        self.write(12, 1)
        self.step(100000)
        self.assertEqual(self.read(4), 1)
        self.assertNotIn("< IRQ raise 10", self.irq_events())
        self.write(12, 2)
        self.assertEqual(self.read(4), 1)
        self.assertIn("< IRQ raise 10", self.irq_events())
        self.write(12, 0)
        self.assertEqual(self.read(4), 1)
        self.assertIn("< IRQ lower 10", self.irq_events())

    def test_reset_clears_pending_and_cancels_timer(self):
        self.write(12, 3)
        self.session.qmp("system_reset")
        self.step(1000000)
        self.assertEqual(self.read(4), 0)
        self.assertEqual(self.read(16), 0)
        self.assertEqual(self.read(12), 0)

    def test_rearm_replaces_deadline_and_clears_previous_level(self):
        self.write(8, 10)
        self.write(12, 3)
        self.step(5000)
        self.write(12, 3)
        self.step(5000)
        self.assertEqual(self.read(4), 0)
        self.step(5000)
        self.assertEqual(self.read(4), 1)
        self.write(12, 3)
        self.assertEqual(self.read(4), 0)
        self.step(10000)
        self.assertEqual(self.read(16), 2)

    def test_invalid_accesses_preserve_state(self):
        for offset, value in ((8, 0), (8, 1000001), (12, 4), (4, 2), (0, 1), (16, 1)):
            self.write(offset, value)
        self.session.qtest(f"writeb {BASE + 12:#x} 3")
        self.assertEqual(self.read(8), 100)
        self.assertEqual(self.read(12), 0)
        self.assertEqual(self.read(20), 0xFFFFFFFF)
        self.step(1000000)
        self.assertEqual(self.read(16), 0)
