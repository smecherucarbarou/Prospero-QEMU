#!/usr/bin/env bash
# Clean comparison build: deliberately never runs prepare_qemu.py.
set -euo pipefail
export PATH="/ucrt64/bin:/usr/bin:$PATH"
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PIN=98b060da3a4f92b2a994ead5b16a87e783baf77c
SOURCE="$ROOT/build/qemu-upstream-src"
if [ ! -d "$SOURCE" ]; then
    git -C "$ROOT/third_party/qemu" worktree add --detach "$SOURCE" "$PIN"
fi
test "$(git -C "$SOURCE" rev-parse HEAD)" = "$PIN"
test -z "$(git -C "$SOURCE" status --porcelain --untracked-files=no)"
mkdir -p "$ROOT/build/qemu-upstream"
cd "$ROOT/build/qemu-upstream"
if [ ! -f build.ninja ]; then
    "$SOURCE/configure" --target-list=x86_64-softmmu --without-default-features \
      --enable-tcg --enable-sdl --enable-pixman --disable-docs --disable-rust \
      --disable-tools --disable-guest-agent --python="$(command -v python)"
fi
ninja -j "${JOBS:-2}" qemu-system-x86_64.exe
