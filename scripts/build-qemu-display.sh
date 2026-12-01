#!/usr/bin/env bash
# Separate SDL/pixman build; preserves the existing headless executable.
set -euo pipefail
export PATH="/ucrt64/bin:/usr/bin:$PATH"
ROOT=$(cd "$(dirname "$0")/.." && pwd)
python "$ROOT/scripts/prepare_qemu.py"
pkg-config --exists sdl2 pixman-1
mkdir -p "$ROOT/build/qemu-display"
cd "$ROOT/build/qemu-display"
if [ ! -f build.ninja ]; then
    "$ROOT/third_party/qemu/configure" \
      --target-list=x86_64-softmmu --without-default-features \
      --enable-tcg --enable-sdl --enable-pixman --disable-docs --disable-rust \
      --disable-tools --disable-guest-agent --python="$(command -v python)"
fi
target=qemu-system-x86_64
case "$(uname -s)" in MINGW*|MSYS*) target="$target.exe" ;; esac
ninja -j "${JOBS:-2}" "$target"
