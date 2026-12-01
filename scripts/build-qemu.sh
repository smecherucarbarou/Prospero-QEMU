#!/usr/bin/env bash
# Run from MSYS2 UCRT64 or a Linux development shell. No Sony inputs fetched.
set -euo pipefail
export PATH="/ucrt64/bin:/usr/bin:$PATH"
ROOT=$(cd "$(dirname "$0")/.." && pwd)
python "$ROOT/scripts/prepare_qemu.py"
mkdir -p "$ROOT/build/qemu"
cd "$ROOT/build/qemu"
if [ ! -f build.ninja ]; then
    "$ROOT/third_party/qemu/configure" \
      --target-list=x86_64-softmmu --without-default-features \
      --enable-tcg --disable-docs --disable-rust \
      --disable-tools --disable-guest-agent \
      --python="$(command -v python)"
fi
# 16 GiB host; keep compiler concurrency bounded.
target=qemu-system-x86_64
case "$(uname -s)" in MINGW*|MSYS*) target="$target.exe" ;; esac
ninja -j "${JOBS:-2}" "$target"
