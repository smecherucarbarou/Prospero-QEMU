"""Entry point: python scripts/lab.py --help. All executions are bounded."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import run_guest


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("command", choices=["baseline", "titania", "negative-control", "ioapic", "ioapic-negative-control"])
    parser.add_argument("--qemu")
    parser.add_argument("--firmware-dir")
    parser.add_argument("--timeout", type=int, default=30)
    args = parser.parse_args()
    report, _ = run_guest(args.qemu, args.command != "baseline", args.timeout,
                          args.firmware_dir, attach_device=args.command != "negative-control",
                          ioapic=args.command.startswith("ioapic"), attach_irq_device=args.command != "ioapic-negative-control")
    if args.command in ("negative-control", "ioapic-negative-control"):
        # A timeout or failure to launch is not the expected negative result.
        sys.exit(0 if report.get("expected_failure_verified") else 1)
    sys.exit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
