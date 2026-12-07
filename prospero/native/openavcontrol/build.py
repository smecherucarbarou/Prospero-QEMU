# SPDX-License-Identifier: MIT
"""Build the independently authored optional 7.00 interoperability provider."""
from pathlib import Path
from prospero.native.openminisyscore.build import build_openminisyscore


def build(out: Path, dynlib: Path, native_display_probe: bool = False,
          native_buffer_probe: bool = False, native_surface_probe: bool = False,
          native_flip_probe: bool = False, native_sdr_mode: bool = False):
    if native_display_probe and native_sdr_mode:
        raise ValueError("choose the timing probe or the SDR modeset transaction")
    native_display_probe = native_display_probe or (native_flip_probe and not native_sdr_mode)
    native_surface_probe = native_surface_probe or native_flip_probe
    native_buffer_probe = native_buffer_probe or native_surface_probe
    return build_openminisyscore(
        str(out), str(dynlib), src_dir=Path(__file__).parent,
        source_files=["main.c", "display.c", "../../openminisyscore/src/sys.c"] +
                     (["display_probe.c"] if native_display_probe else []) +
                     (["buffer_probe.c"] if native_buffer_probe else []) +
                     (["surface_probe.c"] if native_surface_probe else []),
        extra_cflags=["-Oz"] +
                     (["-DOAV_NATIVE_DISPLAY_PROBE=1"] if native_display_probe else []) +
                     (["-DOAV_NATIVE_BUFFER_PROBE=1"] if native_buffer_probe else []) +
                     (["-DOAV_NATIVE_SURFACE_PROBE=1"] if native_surface_probe else []) +
                     (["-DOAV_NATIVE_FLIP_PROBE=1"] if native_flip_probe else []) +
                     (["-DOAV_NATIVE_SDR_MODE=1"] if native_sdr_mode else []),
        module_name="openavcontrol", image_path="/OpenAvControl.elf",
        dynlib_min_size=0x5D0)


if __name__ == "__main__":
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument("output", type=Path)
    p.add_argument("--dynlib-dir", required=True, type=Path)
    p.add_argument("--native-display-probe", action="store_true",
                   help="exercise native 7.00 timing ioctls; no surface or ready flag")
    p.add_argument("--native-buffer-probe", action="store_true",
                   help="try native direct-memory allocate/map/unmap/release; no frame submitted")
    p.add_argument("--native-surface-probe", action="store_true",
                   help="exercise recovered native DCE context/surface lifecycle on a diagnostic allocation")
    p.add_argument("--native-flip-probe", action="store_true",
                   help="submit the diagnostic allocation through native DCE; includes timing and surface probes")
    p.add_argument("--native-sdr-mode", action="store_true",
                   help="try one native DCE transaction and expose its virtual HDMI sink on success")
    a = p.parse_args()
    build(a.output, a.dynlib_dir, a.native_display_probe, a.native_buffer_probe,
          a.native_surface_probe, a.native_flip_probe, a.native_sdr_mode)
