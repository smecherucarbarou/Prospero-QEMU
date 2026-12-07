#!/usr/bin/env bash
# Build the single Prospero QEMU executable and its monitor plugin.
#
#   scripts/build-prospero-qemu.sh [BUILD_DIR]
#
# Source: pristine QEMU v11.0.0 exported from third_party/qemu (commit
# 98b060d), the patch series in prospero/qemu/series, and the new files
# under prospero/qemu/tree.  Works on Linux and in MSYS2 UCRT64 on Windows.
# Environment: QEMU_UPSTREAM (git repo with 98b060d), JOBS, PYTHON.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
UPSTREAM=${QEMU_UPSTREAM:-$ROOT/third_party/qemu}
BUILD=${1:-$ROOT/build/prospero-qemu}
JOBS=${JOBS:-2}
REV=98b060d
SRC=$BUILD/src
OUT=$BUILD/out

mkdir -p "$BUILD"
if [ ! -f "$SRC/.prospero-stamp" ] || [ "$(cat "$SRC/.prospero-stamp")" != "$(cat "$ROOT/prospero/qemu/series" "$ROOT"/prospero/qemu/patches/*.patch | sha256sum)" ]; then
    rm -rf "$SRC"; mkdir -p "$SRC"
    git -C "$UPSTREAM" archive --format=tar "$REV" | tar -x -C "$SRC"
    for sub in dtc keycodemapdb berkeley-softfloat-3 berkeley-testfloat-3; do
        if [ -d "$UPSTREAM/subprojects/$sub" ] && [ -n "$(ls -A "$UPSTREAM/subprojects/$sub")" ]; then
            cp -a "$UPSTREAM/subprojects/$sub" "$SRC/subprojects/"
        fi
    done
    grep -v '^#' "$ROOT/prospero/qemu/series" | while read -r p; do
        [ -n "$p" ] || continue
        (cd "$SRC" && patch -p1 -s --no-backup-if-mismatch < "$ROOT/$p")
    done
    # Offline builds: the floating-point self-tests need the softfloat
    # subproject (not vendored).  They are skipped by upstream on Windows.
    if [ ! -d "$SRC/subprojects/berkeley-softfloat-3" ]; then
        sed -i '1i subdir_done()' "$SRC/tests/fp/meson.build"
    fi
    cat "$ROOT/prospero/qemu/series" "$ROOT"/prospero/qemu/patches/*.patch | sha256sum > "$SRC/.prospero-stamp"
fi
# New Prospero sources are copied on every build so edits are picked up.
cp -R "$ROOT/prospero/qemu/tree/." "$SRC/"

if [ ! -f "$OUT/build.ninja" ]; then
    mkdir -p "$OUT"
    extra=()
    case "$(uname -s)" in MINGW*|MSYS*) extra+=(--disable-sdl) ;; esac
    (cd "$OUT" && "$SRC/configure" ${PYTHON:+--python="$PYTHON"} \
        --target-list=x86_64-softmmu --enable-plugins --disable-docs \
        --disable-werror --disable-gtk --disable-vnc --disable-opengl \
        --disable-spice --disable-curses --disable-libusb --disable-usb-redir \
        --disable-tools --disable-guest-agent "${extra[@]}")
fi
plugin=$(ninja -C "$OUT" -t targets all | sed -n "s|^\(contrib/plugins/[^:]*prospero-mon\.[a-z]*\):.*|\1|p" | head -1)
exe=qemu-system-x86_64
case "$(uname -s)" in MINGW*|MSYS*) exe=$exe.exe ;; esac
ninja -C "$OUT" -j "$JOBS" "$exe" "$plugin"
echo "$OUT/$exe"
