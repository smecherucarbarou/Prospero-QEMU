"""Prepare source-only trampoline variant, omitting one console binary patch.

No kernel fetched, modified or executed. Remaining 675 patches stay in place.
This is preparation for a future authorized kernel A/B experiment, not proof
that its original console path boots successfully.
"""
from pathlib import Path
import re
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.audit import REFERENCE, parse_patches
from ps5lab.harness import ROOT, sha256, write_json


def main():
    source = REFERENCE / "wp3_boot"
    text = (source / "patches.inc").read_text()
    patches = parse_patches(text)
    target = [p for p in patches if p["offset"] == 0x349BC0]
    if len(target) != 1 or "putc->debugcon" not in target[0]["annotation"]:
        raise SystemExit("Expected unique reviewed console patch missing")
    pattern = r"^\s*dd 0x00349bc0[^\n]*\n\s*dd \d+\n\s*db [\d,]+\n\s*db [\d,]+"
    variant, count = re.subn(pattern, "\n; Titania putc patch omitted: use actual MMIO model.", text, flags=re.M)
    if count != 1:
        raise SystemExit("Refusing ambiguous patch removal")
    variant = variant.replace("PATCH_COUNT equ 676", "PATCH_COUNT equ 675")
    remaining = parse_patches(variant)
    if remaining != [p | {"source_line": q["source_line"]} for p, q in
                     zip([p for p in patches if p != target[0]], remaining)]:
        raise SystemExit("Variant changed unrelated patch data")
    output = ROOT / "build/uart-variant"
    output.mkdir(parents=True, exist_ok=True)
    (output / "patches.inc").write_text(variant, encoding="utf-8")
    for name in ("trampoline.asm", "tramp.ld", "meta.inc", "params.inc"):
        (output / name).write_bytes((source / name).read_bytes())
    write_json(output / "manifest.json", {"removed": target[0], "remaining_count": 675,
               "status": "source variant only; original kernel path not tested",
               "files": {p.name: sha256(p) for p in output.iterdir() if p.name != "manifest.json"}})
    print(output)


if __name__ == "__main__":
    main()
