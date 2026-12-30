#!/usr/bin/env bash
# Build the single Prospero QEMU executable and its monitor plugin.
#
#   scripts/build-prospero-qemu.sh [BUILD_DIR]
#
# Source: pristine QEMU v11.0.0 exported from third_party/qemu (commit
# 98b060d), the patch series in prospero/qemu/series, and the new files
# under prospero/qemu/tree.  Works on Linux and in MSYS2 UCRT64 on Windows.
# Environment: QEMU_UPSTREAM (git repo with 98b060d), PROSPERO_DATA_ROOT (folder
# with third_party/, default: this checkout), JOBS, PYTHON, GIT,
# PROSPERO_VULKAN_SDK (optional Vulkan SDK; by default the backend is compiled
# against its built-in Vulkan ABI, independent of any SDK on the host),
# QEMU_IMG=1 (also build qemu-img, in BUILD_DIR/tools), SOURCE_DATE_EPOCH
# (link time stored in the binaries; default: date of the QEMU commit).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
# third_party/ is not in Git: a worktree takes it from PROSPERO_DATA_ROOT.
DATA=${PROSPERO_DATA_ROOT:-$ROOT}
case "$DATA" in [A-Za-z]:*) DATA=$(cygpath -u "$DATA") ;; esac
UPSTREAM=${QEMU_UPSTREAM:-$DATA/third_party/qemu}
BUILD=${1:-$ROOT/build/prospero-qemu}
case "$BUILD" in [A-Za-z]:*) BUILD=$(cygpath -u "$BUILD") ;; esac
JOBS=${JOBS:-2}
REV=98b060d
SRC=$BUILD/src
OUT=$BUILD/out
SERIES=$ROOT/prospero/qemu/series

# An inherited VULKAN_SDK would silently change the compiled Vulkan ABI.
unset VULKAN_SDK
if [ -n "${PROSPERO_VULKAN_SDK:-}" ]; then export VULKAN_SDK=$PROSPERO_VULKAN_SDK; fi

# A fixed link time makes two builds of the same sources byte-identical.
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$("${GIT:-git}" -C "$UPSTREAM" log -1 --format=%ct "$REV")}

patches() { tr -d '\r' < "$SERIES" | sed -e '/^#/d' -e '/^[[:space:]]*$/d'; }
# Covers the series file and every patch it names, in order.
fingerprint() {
    { cat "$SERIES"; patches | while read -r p; do sha256sum < "$ROOT/$p" || exit 1; done; } | sha256sum
}
STAMP=$(fingerprint)

mkdir -p "$BUILD"
if [ ! -f "$SRC/.prospero-stamp" ] || [ "$(cat "$SRC/.prospero-stamp")" != "$STAMP" ]; then
    rm -rf "$SRC"; mkdir -p "$SRC"
    "${GIT:-git}" -c core.autocrlf=false -C "$UPSTREAM" archive --format=tar "$REV" | tar -x -C "$SRC"
    for sub in dtc keycodemapdb berkeley-softfloat-3 berkeley-testfloat-3; do
        if [ -d "$UPSTREAM/subprojects/$sub" ] && [ -n "$(ls -A "$UPSTREAM/subprojects/$sub")" ]; then
            cp -a "$UPSTREAM/subprojects/$sub" "$SRC/subprojects/"
        fi
    done
    # configure needs setuptools and wheel; take the pinned copies, not PyPI.
    cp "$DATA"/third_party/wheels/*.whl "$SRC/python/wheels/"
    patches | while read -r p; do
        (cd "$SRC" && patch -p1 -s --no-backup-if-mismatch < "$ROOT/$p")
    done
    # Offline builds: the floating-point self-tests need the softfloat
    # subproject (not vendored).  They are skipped by upstream on Windows.
    if [ ! -d "$SRC/subprojects/berkeley-softfloat-3" ]; then
        sed -i '1i subdir_done()' "$SRC/tests/fp/meson.build"
    fi
    echo "$STAMP" > "$SRC/.prospero-stamp"
fi
# New Prospero sources are copied on every build so edits are picked up.
cp -R "$ROOT/prospero/qemu/tree/." "$SRC/"

configure_in() {
    local dir=$1 extra=(); shift
    if [ -f "$dir/build.ninja" ]; then return; fi
    mkdir -p "$dir"
    case "$(uname -s)" in
        MINGW*|MSYS*)
            if pkg-config --exists sdl2 2>/dev/null; then
                extra+=(--enable-sdl)
            else
                extra+=(--disable-sdl)
            fi ;;
    esac
    # --disable-download keeps configure offline but would also turn the
    # bundled libfdt off, so that one is selected explicitly.
    (cd "$dir" && "$SRC/configure" ${PYTHON:+--python="$PYTHON"} \
        --target-list=x86_64-softmmu --enable-plugins --disable-docs \
        --disable-werror --disable-gtk --disable-vnc --disable-opengl \
        --disable-spice --disable-curses --disable-libusb --disable-usb-redir \
        --disable-guest-agent --disable-download \
        --enable-fdt=internal "${extra[@]}" "$@")
}
configure_in "$OUT" --disable-tools
plugin=$(ninja -C "$OUT" -t targets all | sed -n "s|^\(contrib/plugins/[^:]*prospero-mon\.[a-z]*\):.*|\1|p" | head -1)
exe_suffix=$(sed -n 's/^EXESUF=//p' "$OUT/config-host.mak")
binary=qemu-system-x86_64$exe_suffix
ninja -C "$OUT" -j "$JOBS" "$binary" "$plugin"
if [ -n "${QEMU_IMG:-}" ]; then
    configure_in "$BUILD/tools" --enable-tools
    ninja -C "$BUILD/tools" -j "$JOBS" "qemu-img$exe_suffix"
    echo "$BUILD/tools/qemu-img$exe_suffix"
fi
echo "$OUT/$binary"
