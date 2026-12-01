"""Apply our small, reviewable overlay only to the pinned QEMU checkout."""
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
QEMU_COMMIT = "98b060da3a4f92b2a994ead5b16a87e783baf77c"


def apply_cpu_overlay(source):
    """Validate the entire overlapping patch series against pinned pristine bytes.

    Reverse-checking each older patch fails when a newer patch changes its
    context. Build all known intermediate states in a disposable tree instead;
    accept only exact known states, refusing unrelated edits before any writes.
    """
    import tempfile
    patches = sorted((ROOT / 'qemu-overlay/patches').glob('*.patch'))
    paths = sorted({line[6:] for patch in patches for line in patch.read_text().splitlines()
                    if line.startswith('--- a/')})
    permitted = {p: set() for p in paths}
    with tempfile.TemporaryDirectory(prefix='ps5lab-qemu-overlay-') as scratch:
        scratch = Path(scratch)
        for p in paths:
            raw = subprocess.check_output(['git','-C',str(source),'show','HEAD:'+p])
            destination = scratch/p; destination.parent.mkdir(parents=True,exist_ok=True)
            destination.write_bytes(raw); permitted[p].add(raw.replace(b'\r\n',b'\n'))
        for patch in patches:
            subprocess.run(['git','apply','--check',str(patch)],cwd=scratch,check=True)
            subprocess.run(['git','apply',str(patch)],cwd=scratch,check=True)
            for p in paths: permitted[p].add((scratch/p).read_bytes().replace(b'\r\n',b'\n'))
        actual = {p:(source/p).read_bytes().replace(b'\r\n',b'\n') for p in paths}
        for p in paths:
            if actual[p] not in permitted[p]:
                raise SystemExit('Refusing unrelated CPU source changes: '+p)
        for p in paths:
            desired = (scratch/p).read_bytes().replace(b'\r\n',b'\n')
            if actual[p] != desired: (source/p).write_bytes(desired)


def main():
    source = ROOT / "third_party/qemu"
    head = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"], text=True).strip()
    if head != QEMU_COMMIT:
        raise SystemExit(f"Refusing unknown QEMU revision: {head}")
    apply_cpu_overlay(source)
    trace_file = source / "hw/char/trace-events"
    trace_original = subprocess.check_output(["git", "-C", str(source), "show", "HEAD:hw/char/trace-events"])
    trace_addition = (ROOT / "qemu-overlay/hw/char/trace-events.fragment").read_bytes()
    actual = trace_file.read_bytes().replace(b"\r\n", b"\n")
    if actual not in (trace_original, trace_original + trace_addition):
        raise SystemExit("Refusing unrelated char/trace-events changes")
    if actual != trace_original + trace_addition:
        trace_file.write_bytes(trace_original + trace_addition)
    overlay = ROOT / "qemu-overlay/hw/char/ps5-titania-uart.c"
    target = source / "hw/char/ps5-titania-uart.c"
    meson = source / "hw/char/meson.build"
    original = subprocess.check_output(["git", "-C", str(source), "show", "HEAD:hw/char/meson.build"])
    addition = b"\nsystem_ss.add(when: 'CONFIG_ISA_BUS', if_true: files('ps5-titania-uart.c'))\n"
    if meson.read_bytes().replace(b"\r\n", b"\n") not in (original, original + addition):
        raise SystemExit("Refusing to overwrite unrelated meson.build changes")
    if not target.exists() or target.read_bytes() != overlay.read_bytes():
        print("Refreshing the local overlay from its version-controlled source")
        target.write_bytes(overlay.read_bytes())
    if meson.read_bytes() != original + addition:
        meson.write_bytes(original + addition)
    lab_source = ROOT / "qemu-overlay/hw/misc/ps5lab-irq-timer.c"
    lab_target = source / "hw/misc/ps5lab-irq-timer.c"
    misc_meson = source / "hw/misc/meson.build"
    misc_original = subprocess.check_output(["git", "-C", str(source), "show", "HEAD:hw/misc/meson.build"])
    misc_addition = b"\nsystem_ss.add(when: 'CONFIG_ISA_BUS', if_true: files('ps5lab-irq-timer.c'))\n"
    if misc_meson.read_bytes().replace(b"\r\n", b"\n") not in (misc_original, misc_original + misc_addition):
        raise SystemExit("Refusing to overwrite unrelated misc/meson.build changes")
    if not lab_target.exists() or lab_target.read_bytes() != lab_source.read_bytes():
        lab_target.write_bytes(lab_source.read_bytes())
    if misc_meson.read_bytes() != misc_original + misc_addition:
        misc_meson.write_bytes(misc_original + misc_addition)
    print(json.dumps({"qemu_commit": head, "overlay_sha256": hashlib.sha256(overlay.read_bytes()).hexdigest()}, indent=2))


if __name__ == "__main__":
    main()
