"""Static reference audit. Never imports or executes reference scripts."""
import ast
import base64
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import zlib

from .harness import ROOT, sha256, write_json

REFERENCE_COMMIT = "429fe62d1f611f09a925354ab17f5ef65e1786bd"
REFERENCE = ROOT / "third_party/ps5-kernel-qemu"


def parse_patches(text):
    records = []
    pattern = re.compile(r"^\s*dd (0x[0-9a-fA-F]+)\s*;([^\n]*)\n\s*dd (\d+)\s*\n\s*db ([\d,]+)\s*\n\s*db ([\d,]+)", re.M)
    for match in pattern.finditer(text):
        offset, annotation, length, old, new = match.groups()
        old_bytes = bytes(int(x) for x in old.split(","))
        new_bytes = bytes(int(x) for x in new.split(","))
        if len(old_bytes) != int(length) or len(new_bytes) != int(length):
            raise ValueError(f"Patch size mismatch at {offset}")
        lower = annotation.lower()
        if any(x in lower for x in ("vmmcall", "rdmsr", "wrmsr", "debugcon", "hpet", "uart")):
            category = "missing-hardware-or-hypervisor"
        elif any(x in lower for x in ("residue", "stale", "wipe", "mutex", "sanitize")):
            category = "live-state-or-memory-sanitization"
        elif any(x in lower for x in ("skip", "stub", "ret0", "disable", "park", "ret-")):
            category = "disabled-or-substituted-functionality"
        elif any(x in lower for x in ("pmap", "dmap", "smap", "phys", "param", "sysinit", "modulep")):
            category = "loader-or-initialization-assumption"
        else:
            category = "requires-manual-review"
        records.append({"offset": int(offset, 16), "length": int(length),
                        "annotation": annotation.strip(), "old_hex": old_bytes.hex(),
                        "new_hex": new_bytes.hex(), "classification_hint": category,
                        "source_line": text[:match.start()].count("\n") + 1})
    declared = int(re.search(r"PATCH_COUNT equ (\d+)", text).group(1))
    if len(records) != declared:
        raise ValueError(f"Parsed {len(records)} of {declared} records; audit cannot be trusted")
    return records


def audit_reference(output=None):
    head = subprocess.check_output(["git", "-C", str(REFERENCE), "rev-parse", "HEAD"], text=True).strip()
    if head != REFERENCE_COMMIT:
        raise ValueError(f"Expected pinned reference {REFERENCE_COMMIT}, got {head}")
    tracked = subprocess.check_output(["git", "-C", str(REFERENCE), "ls-files", "-z"]).decode().split("\0")
    manifest = {name: {"sha256": sha256(REFERENCE / name), "bytes": (REFERENCE / name).stat().st_size}
                for name in tracked if name and (REFERENCE / name).is_file()}
    patches = parse_patches((REFERENCE / "wp3_boot/patches.inc").read_text())
    # Decode data with literal_eval. Do not run the builder or its eval-based alternative.
    builder_ast = ast.parse((REFERENCE / "build_kernel.py").read_text())
    constants = {}
    for node in builder_ast.body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            try:
                constants[node.targets[0].id] = ast.literal_eval(node.value)
            except (ValueError, TypeError):
                pass
    diff = ast.literal_eval(zlib.decompress(base64.b64decode(constants["PATCH_B64"])).decode("ascii"))
    log = (REFERENCE / "serial.log").read_text(errors="replace").splitlines()
    needles = ["PS5-TRAMPOLINE:", "SIE CONFIDENTIAL", "Device configuration finished.",
               "Timecounters tick", "TSC-low", "kthread_add", "kproc_create fail",
               "SceSwapper has nonsleeping lock", "Fatal trap", "panic:"]
    findings = {needle: [{"line": n + 1, "text": line} for n, line in enumerate(log) if needle in line]
                for needle in needles}
    result = {"reference_commit": head, "source_url": "https://github.com/R0nov4/ps5-kernel-qemu",
              "execution": "not executed", "kernel_present": (REFERENCE / "wp3_boot/kernel_raw.bin").is_file(),
              "manifest": manifest, "trampoline_patch_count": len(patches), "patches": patches,
              "classification_note": "Annotation-based triage hints, not a semantic verification of each patch",
              "classification_counts": dict(Counter(p["classification_hint"] for p in patches)),
              "on_disk_diff_records": len(diff), "on_disk_diff_bytes_written": sum(len(chunk) for _, chunk in diff),
              "builder_input_md5": constants["BASE_MD5"], "builder_output_md5": constants["TARGET_MD5"],
              "kernel_expected_bytes": constants["KSIZE"], "upstream_log_lines": len(log),
              "upstream_log_evidence": findings,
              "blocker": "No locally supplied authorized kernel; upstream logs are historical evidence only"}
    output = Path(output) if output else ROOT / "evidence/reference-audit.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    write_json(output, result)
    print(json.dumps({k: result[k] for k in ("reference_commit", "kernel_present", "trampoline_patch_count",
                     "on_disk_diff_records", "classification_counts", "upstream_log_lines")}, indent=2))
    return result
