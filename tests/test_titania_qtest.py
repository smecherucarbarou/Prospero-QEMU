"""Integration tests against the actual custom QEMU MMIO callbacks/timers."""
import os
from pathlib import Path
import subprocess
import unittest

from ps5lab.harness import QemuSession, firmware_path, new_run, qemu_path, runtime_env, write_json

BASE = 0xC1010100


@unittest.skipUnless(os.environ.get("PS5LAB_QEMU"), "set PS5LAB_QEMU to the custom QEMU binary")
class TitaniaQtest(unittest.TestCase):
    def setUp(self):
        self.run = new_run(self._testMethodName)
        self.session = QemuSession(qemu_path(os.environ["PS5LAB_QEMU"]), self.run, [
            "-machine", "pc-i440fx-11.0", "-accel", "qtest", "-m", "256",
            "-nodefaults", "-display", "none", "-nic", "none",
            "-chardev", "file,id=tx,path=titania.log", "-device",
            "ps5-titania-uart,chardev=tx,tx-delay-ns=1000" + (",x-sony-init-compat=on" if getattr(self,"compat",False) else ""), "-d", "guest_errors,unimp",
            "-D", "device-errors.log",
        ], qtest=True)
        self.session.__enter__()
        self.addCleanup(self.session.close)

    def read(self, offset=0xC):
        return int(self.session.qtest(f"readl {BASE + offset:#x}"), 0)

    def write(self, value, offset=4):
        self.session.qtest(f"writel {BASE + offset:#x} {value:#x}")

    def step(self, ns=1000):
        self.session.qtest(f"clock_step {ns}")

    def contents(self):
        return (self.run / "titania.log").read_bytes()

    def test_tx_busy_deadline_and_low_byte(self):
        self.assertEqual(self.read(), 0)
        self.write(0x12340041)
        self.assertEqual(self.read(), 0x800)
        self.assertEqual(self.contents(), b"")
        self.step(999)
        self.assertEqual(self.read(), 0x800)
        self.step(1)
        self.assertEqual(self.read(), 0)
        self.assertEqual(self.contents(), b"A")

    def test_overrun_preserves_first_byte(self):
        self.write(ord("A"))
        self.write(ord("B"))
        self.step()
        self.assertEqual(self.contents(), b"A")
        self.assertEqual(self.read(), 0)

    def test_reset_cancels_pending_tx(self):
        self.write(ord("A"))
        self.session.qmp("system_reset")
        self.assertEqual(self.read(), 0)
        self.step(10000)
        self.assertEqual(self.contents(), b"")
        self.write(ord("B"))
        self.step()
        self.assertEqual(self.contents(), b"B")

    def test_unknown_register_is_not_success(self):
        for offset in (0, 4, 8):
            self.assertEqual(self.read(offset), 0xFFFFFFFF)
        self.write(0xDEADBEEF, 0xC)
        self.assertEqual(self.read(), 0)
        self.assertEqual(self.contents(), b"")

    def test_invalid_width_and_alignment_do_not_transmit(self):
        self.session.qtest(f"writeb {BASE + 4:#x} 0x41")
        self.session.qtest(f"writew {BASE + 4:#x} 0x4243")
        self.session.qtest(f"writel {BASE + 5:#x} 0x44454647")
        self.step()
        self.assertEqual(self.read(), 0)
        self.assertEqual(self.contents(), b"")

    def test_consecutive_bytes_include_nul(self):
        payload = b"console\x00\xff\n"
        for byte in payload:
            self.write(byte)
            self.step()
        self.assertEqual(self.contents(), payload)

    def test_no_alias_in_adjacent_unmapped_space(self):
        self.session.qtest(f"writel {BASE + 0x14:#x} 0x41")
        self.step()
        self.assertEqual(self.read(), 0)
        self.assertEqual(self.contents(), b"")

    def test_migration_is_explicitly_rejected(self):
        with self.assertRaisesRegex(RuntimeError, "no migration support"):
            self.session.qmp("migrate", {"uri": "file:unvalidated-migration.bin"})


@unittest.skipUnless(os.environ.get("PS5LAB_QEMU"), "set PS5LAB_QEMU to the custom QEMU binary")
class TitaniaFailureTests(unittest.TestCase):
    def invalid_launch(self, extra):
        run = new_run(self._testMethodName)
        argv = [qemu_path(os.environ["PS5LAB_QEMU"]), "-L", firmware_path(),
                "-machine", "pc-i440fx-11.0", "-accel", "tcg", "-nodefaults",
                "-m", "256", "-display", "none", "-S", *extra]
        result = subprocess.run(argv, cwd=run, env=runtime_env(), capture_output=True, timeout=10)
        write_json(run / "launch.json", {"argv": argv, "exit_code": result.returncode})
        (run / "stderr.log").write_bytes(result.stderr)
        self.assertNotEqual(result.returncode, 0)
        return result.stderr.decode(errors="replace")

    def test_missing_backend_rejected(self):
        self.assertIn("requires a connected chardev", self.invalid_launch(["-device", "ps5-titania-uart"]))

    def test_invalid_timing_rejected(self):
        for delay in (0, 1000000001):
            with self.subTest(delay=delay):
                self.assertIn("tx-delay-ns must be", self.invalid_launch([
                    "-chardev", "null,id=tx", "-device", f"ps5-titania-uart,chardev=tx,tx-delay-ns={delay}"]))

    def test_conflicting_mapping_rejected(self):
        self.assertIn("MMIO conflicts", self.invalid_launch([
            "-chardev", "null,id=a", "-chardev", "null,id=b", "-device", "ps5-titania-uart,chardev=a",
            "-device", "ps5-titania-uart,chardev=b"]))

    def test_backend_error_keeps_busy_without_false_completion(self):
        run = new_run(self._testMethodName)
        with QemuSession(qemu_path(os.environ["PS5LAB_QEMU"]), run, [
                "-machine", "pc-i440fx-11.0", "-accel", "qtest", "-m", "256",
                "-nodefaults", "-display", "none", "-nic", "none",
                "-chardev", "socket,id=tx,host=127.0.0.1,port=0,server=on,wait=off",
                "-device", "ps5-titania-uart,chardev=tx", "-d", "guest_errors", "-D", "device-errors.log",
        ], qtest=True) as session:
            session.qtest(f"writel {BASE + 4:#x} 0x41")
            session.qtest("clock_step 1000")
            self.assertEqual(int(session.qtest(f"readl {BASE + 12:#x}"), 0), 0x800)
            session.qtest("clock_step 1000000")
            self.assertEqual(int(session.qtest(f"readl {BASE + 12:#x}"), 0), 0x800)
        self.assertIn("TX backend unavailable, byte retained", (run / "device-errors.log").read_text())


if __name__ == "__main__":
    unittest.main()


@unittest.skipUnless(os.environ.get("PS5LAB_QEMU"), "custom QEMU required")
class TitaniaCompatQtest(unittest.TestCase):
    compat=True
    setUp=TitaniaQtest.setUp
    read=TitaniaQtest.read
    write=TitaniaQtest.write
    step=TitaniaQtest.step
    contents=TitaniaQtest.contents

    def test_config_retention_rmw_and_reset(self):
        self.assertEqual(self.read(8),0xffffffff)
        self.write(self.read(8)&0xfffffe00,8)
        self.assertEqual(self.read(8),0xfffffe00)
        self.write(0xa5a51234,8)
        self.assertEqual(self.read(8),0xa5a51234)
        self.session.qmp('system_reset')
        self.assertEqual(self.read(8),0xffffffff)
        self.assertEqual(self.read(0),0)
        self.assertEqual(self.contents(),b'')

    def test_bad_width_does_not_change_control_or_transmit(self):
        self.session.qtest(f'writeb {BASE+8:#x} 0')
        self.session.qtest(f'writew {BASE+8:#x} 0')
        self.assertEqual(self.read(8),0xffffffff)
        self.write(0x41);self.step()
        self.assertEqual(self.contents(),b'A')
        self.assertEqual(self.read(8),0xffffffff)
