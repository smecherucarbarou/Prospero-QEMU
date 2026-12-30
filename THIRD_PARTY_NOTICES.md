# Third-Party Notices

Prospero-QEMU does not vendor proprietary binaries, firmware images, or large
upstream source trees in this repository. External repositories and headers
referenced by `tools.lock.json` or used during build and testing retain their
respective upstream licenses:

## Build Dependencies (Required for QEMU / GPU Lab)

1. **QEMU** (`https://github.com/qemu/qemu.git`, tag `v11.0.0`, commit `98b060da3a4f92b2a994ead5b16a87e783baf77c`)
   - **License:** Primarily `GPL-2.0-only` / `GPL-2.0-or-later` (with individual
     subsystems under BSD, MIT, or LGPL as documented in QEMU's `COPYING` and
     source headers).
   - **Usage:** Upstream base for `prospero/qemu/patches/`, `qemu-overlay/patches/`,
     `prospero/qemu/tree/`, and `qemu-overlay/`.
   - **Note:** Combined binary builds of `qemu-system-x86_64` incorporating QEMU
     and Prospero device models are distributed under the terms of the GNU
     General Public License (GPL-2.0-or-later).

2. **Khronos Vulkan-Headers** (`https://github.com/KhronosGroup/Vulkan-Headers.git`, tag `v1.4.357`, commit `e3b1eec08173d6b825cd3ac88c885a63b621504a`)
   - **License:** `Apache-2.0` OR `MIT`.
   - **Usage:** Header-only Vulkan API definitions used when building the host
     Vulkan capability probe and GPU laboratory tests under `gpu/`.

3. **LibAtrac9** (`prospero/qemu/tree/hw/i386/prospero/libatrac9/`, Copyright (c) 2018 Alex Barney)
   - **License:** `MIT` (full text in `prospero/qemu/tree/hw/i386/prospero/libatrac9/LICENSE`).
   - **Usage:** Vendored ATRAC9 audio decoder linked as a static helper library
     for the AJM audio job manager (`ajm_at9.c`).

## Optional Historical Research References

These entries are **not** required to build Prospero-QEMU or run synthetic tests.
They are pinned in `tools.lock.json` only for historical comparison and offline
metadata inspection:

3. **ps5-kernel-qemu** (`https://github.com/R0nov4/ps5-kernel-qemu.git`, commit `429fe62d1f611f09a925354ab17f5ef65e1786bd`)
   - **Usage:** Historical reference repository used during early architectural
     comparison (`docs/REFERENCE_COMPARISON.md`). Retains its upstream license.

4. **ps5-official-firmware-list** (`https://github.com/MewX/ps5-official-firmware-list.git`, commit `6f4bc337885d51280529b729fed69ae11754066a`)
   - **Usage:** Public firmware version metadata catalog. Retains its upstream
     license.

## Optional Python Test Dependencies

- **Capstone** (`capstone`, BSD-3-Clause) — Used by instruction-semantics unit
  tests in `tests/` (`ps5lab` x86 decoding probes).
