"""Join pinned source reports to patch ranges; never run reference code."""
import ast
import base64
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys
import zlib
import hashlib
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.audit import REFERENCE, REFERENCE_COMMIT, parse_patches
from ps5lab.harness import ROOT, write_json


def main(reference=REFERENCE,pin=REFERENCE_COMMIT,output=None):
    reference=Path(reference)
    head = subprocess.check_output(["git", "-C", str(reference), "rev-parse", "HEAD"], text=True).strip()
    if head != pin: raise SystemExit("Reference pin mismatch")
    # The user's independent reference experiments may change logs/run.sh or
    # add local images. Audit pinned source objects without resetting that work.
    def pinned(name):
        return subprocess.check_output(["git","-C",str(reference),"show",f"{pin}:{name}"])
    patches = parse_patches(pinned("wp3_boot/patches.inc").decode("utf-8"))
    source = reference / "ps5_wp1/wp1_2_msr.json"
    msrs = json.loads(pinned("ps5_wp1/wp1_2_msr.json"))
    constants = {}
    for node in ast.parse(pinned("build_kernel.py").decode("utf-8")).body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            try: constants[node.targets[0].id] = ast.literal_eval(node.value)
            except (ValueError, TypeError): pass
    fragments = ast.literal_eval(zlib.decompress(base64.b64decode(constants["PATCH_B64"])).decode("ascii"))
    kva = 0xFFFFFFFF9E3F0000
    def runtime_cover(va):
        return any(kva + p["offset"] <= va < kva + p["offset"] + p["length"] for p in patches)
    def disk_cover(va):
        return any(kva + off <= va < kva + off + len(data) for off, data in fragments)
    joins, tsc = Counter(), []
    for site in msrs["verified_sites"]:
        va = int(site["va"], 16)
        match = re.fullmatch(r"(?:mov(?:abs)? [er]cx, |const )(0x[0-9a-f]+)", site["ecx"])
        if match and runtime_cover(va): joins[match[1]] += 1
        if match and int(match[1], 16) == 0x10:
            tsc.append({"va": site["va"], "direction": site["dir"],
                        "covered_by_runtime_patch": runtime_cover(va), "covered_by_disk_diff": disk_cover(va)})
    tags = Counter(p["annotation"].split("—", 1)[-1].strip().split("@", 1)[0] for p in patches)
    result = {"reference_commit": head, "reference_executed": False,
              "audit_input_source":"pinned-git-objects; independent worktree changes preserved",
              "scope": "Static joins of reference-authored reports; kernel instruction bytes not independently verified",
              "source_sha256": {str(p.relative_to(reference)): hashlib.sha256(pinned(p.relative_to(reference).as_posix())).hexdigest() for p in
                 (source, reference / "wp3_boot/patches.inc", reference / "wp3_boot/trampoline.asm", reference / "build_kernel.py")},
              "runtime_records": len(patches), "disk_diff_fragments": len(fragments),
              "disk_diff_bytes_written": sum(len(data) for _, data in fragments),
              "annotation_tags": dict(tags.most_common()), "reported_msr_sites": len(msrs["verified_sites"]),
              "reported_msr_aggregate_keys": len(msrs["aggregate"]),
              "runtime_patch_sites_joined_to_constant_msr": dict(joins.most_common()),
              "tsc_sites": tsc, "tsc_existing_patches_retired": 0,
              "mapping": {"kernel_phys": "0x1e3f0000", "kernel_va": hex(kva), "entry": "0xffffffff9e642a90",
                          "kernel_bytes": constants["KSIZE"], "reference_initial_dmap_gib": 1,
                          "titania_phys": "0xc1010100", "titania_dmap_va": "0xffff8e77c1010100",
                          "titania_outside_reference_initial_dmap": True}}
    output = Path(output) if output else ROOT / "build/reference-comparison.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    write_json(output, result)
    print(json.dumps({key: result[key] for key in ("runtime_records", "disk_diff_fragments", "reported_msr_sites", "runtime_patch_sites_joined_to_constant_msr", "tsc_sites")}, indent=2))
    return result


if __name__ == "__main__": main()
