"""Boot the official Alpine ISO on our custom QEMU; never uses Sony images."""
import argparse
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.real_os import prepare_iso, run_suite


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="build/qemu-display/qemu-system-x86_64.exe")
    parser.add_argument("--prepare-only", action="store_true")
    args = parser.parse_args()
    iso = prepare_iso()
    if args.prepare_only:
        print(iso)
        return 0
    report = run_suite(args.qemu, iso)
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
