"""Experimental image inspection, source-built handoff and bounded boot runs."""
import argparse
import copy
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.boot import ROOT, BootInputError, build_synthetic, inspect_image, run_boot, validate_profile
from ps5lab.harness import write_json


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    inspect = sub.add_parser("inspect"); inspect.add_argument("image", type=Path)
    for command in ("build", "run"):
        item = sub.add_parser(command)
        item.add_argument("--profile", type=Path, default=ROOT / "configs/boot/lab-dmap.json")
        if command == "build": item.add_argument("--output", type=Path, default=ROOT / "build/boot/default")
        else:
            item.add_argument("--images", type=Path, required=True)
            item.add_argument("--qemu")
    suite = sub.add_parser("suite"); suite.add_argument("--qemu")
    args = parser.parse_args()
    if args.command == "inspect": print(json.dumps(inspect_image(args.image), indent=2)); return 0
    if args.command in ("build", "run"):
        profile = validate_profile(json.loads(args.profile.read_text(encoding="utf-8-sig")))
        if args.command == "build": print(build_synthetic(profile, args.output)); return 0
        report, _ = run_boot(profile, args.images, args.qemu)
        return 0 if report["expectation_met"] else 1
    base = json.loads((ROOT / "configs/boot/lab-dmap.json").read_text(encoding="utf-8-sig"))
    cases = []
    def case(name, **changes):
        profile = copy.deepcopy(base); profile["name"] = name
        for key, value in changes.items():
            group, field = key.split("__", 1); profile[group][field] = value
        cases.append(profile)
    case("dmap-full")
    case("dmap-rome", cpu__model="EPYC-Rome")
    case("dmap-1g", memory__dmap_gib=1, expect__outcome="fault", expect__vector=14,
         expect__error=0, expect__cr2="0xffff8e77c101010c")
    case("dmap-readonly", memory__uart_readonly=True, expect__outcome="fault", expect__vector=14,
         expect__error=3, expect__cr2="0xffff8e77c1010104")
    case("msr-read-gp", workload__fault_op=1, expect__outcome="fault", expect__vector=13,
         expect__error=0, expect__rcx="0xdeadbeef")
    case("msr-write-gp", workload__fault_op=2, expect__outcome="fault", expect__vector=13,
         expect__error=0, expect__rcx="0xdeadbeef")
    case("tsc-old-zero", cpu__tsc_msr=False, cpu__strict_msr=False, expect__outcome="failure",
         expect__marker="BOOT:FAIL reason=tsc-contract")
    case("ud-fault", workload__fault_op=3, expect__outcome="fault", expect__vector=6, expect__error=0)
    case("halt-timeout", workload__fault_op=4, limits__timeout_s=1, expect__outcome="timeout")
    case("translation-remap", workload__fault_op=5, expect__milestones=["BOOT:translation-remap-ok"])
    case("nx-execute-fault", workload__fault_op=6, expect__outcome="fault", expect__vector=14,
         expect__error=17, expect__cr2="0x100000000", expect__milestones=["BOOT:translation-remap-ok"])
    case("translation-no-invlpg", workload__fault_op=7, expect__outcome="failure",
         expect__marker="BOOT:FAIL reason=translation-stale")
    summary = []
    for profile in cases:
        manifest = build_synthetic(profile, ROOT / "build/boot" / profile["name"])
        report, path = run_boot(profile, manifest, args.qemu)
        summary.append({"case": profile["name"], "run_dir": str(path), "expectation_met": report["expectation_met"],
                        "guest_completed": report["guest_completed"], "fingerprint": report["fingerprint"]})
    # A repeated failing run must yield the same normalized architectural evidence.
    repeat = cases[2]
    report, path = run_boot(repeat, ROOT / "build/boot/dmap-1g/images.json", args.qemu)
    consistent = report["fingerprint"] == summary[2]["fingerprint"] and report["expectation_met"]
    result = {"cases": summary, "repeat_run": str(path), "repeat_fault_fingerprint_equal": consistent,
              "passed": all(x["expectation_met"] for x in summary) and consistent,
              "sony_kernel_executed": False}
    write_json(ROOT / "build/phase3-boot-suite.json", result)
    print(json.dumps({"suite_passed": result["passed"], "repeat_fault_fingerprint_equal": consistent}, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    try: sys.exit(main())
    except (BootInputError, KeyError, ValueError) as exc: raise SystemExit(f"Boot preflight rejected: {exc}")
