# Status and Limitations

**These sources alone do not boot the PlayStation 5 shell or any game.**
The system shell and commercial game results below were observed only in the
private development environment described in the second section. No firmware,
game files, keys, or security-processor bypasses are included in this repository.

## What Can Be Reproduced from This Repository

These require only the build prerequisites. Device behavior is exercised by
11 C unit test suites, `qtest` harnesses, and small independently authored
guests — never by proprietary Sony software or games.

- Building QEMU v11.0.0 with the Prospero patch series (`0001`–`0047`), device
  tree, Vulkan shaders, and `prospero-mon` plugin (0 errors, 0 warnings).
- Running all 11 C unit suites (`scripts/run-unit-tests.py`): RDNA decoder and
  SPIR-V translator, software shader interpreter & GFX10.3 coverage matrix
  (`docs/analysis/shader-coverage.md`), ACV audio DSP, tessellator, GPU command
  processor, Vulkan cache/loss/pipeline keys, DualSense HID, surface tiling/DCC,
  and dirty-page tracking.
- PSP mailbox transport, SBL spawn/reply queueing, keyless one-shot SHA.
- GPU SDMA, interrupt-ring, and display-controller (DCN) register behavior.
- Titania NVMe, virtual flash translation layer, and open NAND interface.
- GPU command processor, compute and graphics draws in software and on Vulkan
  (multi-wave subgroup32, hardware FP16/3D/gather sampling, GPU detile/tile/merge,
  direct image stores, indirect draws, lazy VRAM writeback).
- HEVC Main and Main 10 decoding of self-made clips through VCN + Direct3D 11
  (Windows).
- ACV wave programs, AJM audio jobs (ATRAC9 via `LibAtrac9`, CELT, AC-3/DTS
  encoders), Azalia audio output, Salina GbE, and USB DualSense controller.
- Offline Linux host/source/artifact build checks (`scripts/linux-host.py`,
  `tests/test_linux_host.py`).

## Observed in the Private Development Environment Only

These runs used locally held 13.20 system software, a locally owned game copy,
a private secure-processor compatibility layer, and small in-memory guest
patches. **None of them is included in this repository**, so these results
cannot be reproduced from this checkout alone.

- **System software (13.20):** completes initial setup, logs in a local user,
  and renders the home screen, settings, and control center in 4K at **30 FPS**
  with full-speed guest clock and working audio output.
- **Resident Evil 3 (RE3) — ~19–20 FPS in-game:** boots past title/menus and
  cutscenes and runs playable in-game at **~19–20 FPS** (`50–52 ms/frame`,
  `84–88% <= 3× VSync`, `0` Vulkan errors, `0` visual artifacts) using opt-in
  `PROSPERO_HDMI_RES=1080p` (`3360×1890` internal render resolution) on
  Windows 11 (WHPX + Vulkan, Intel Core i7-10700 + NVIDIA RTX 5060 Ti).
- **Measured Windows bottleneck:** profiling shows the remaining gap to 30 FPS
  is split between the single GPU command-processor thread (~41.5 ms/frame
  active, including ~8.3 ms/frame in Windows Hyper-V dirty-bitmap queries) and
  host GPU frame time (~38–40 ms/frame at internal `3360×1890`).

## Work In Progress (WIP): Linux Host & KVM Acceleration

- **Linux KVM is Work In Progress — not yet implemented.** `machine.c` currently
  accepts only `tcg`, `whpx`, and `qtest`.
- Offline Linux host/source/artifact checks (`scripts/linux-host.py`) and
  KVM migration design notes ([docs/KVM_WIP.md](KVM_WIP.md),
  [docs/analysis/linux-host.md](analysis/linux-host.md)) are included as
  preparation for moving off Windows WHPX dirty-page overhead.
- End-to-end Linux builds and Linux guest execution have not been validated yet.

## Known Issues & Not Validated

- **GPU rendering** has not been validated against real console hardware.
  Surface swizzle equations, mip layout, DCC addressing, and several format/opcode
  details come from public AMD documentation or inference.
- **Known Vulkan qtest failures (6/899):** `test_gpu_precompile` (3 queue-count
  assertions), `test_gpu_bvh.test_groups`, `test_gpu_pointers.test_textures`,
  and `test_gpu_ps_pick.test_group_trusted` currently fail under Vulkan on both
  the development and public trees.
- **C unit tests** under `prospero/qemu/tree/tests/unit/` are built and run via
  `scripts/run-unit-tests.py` rather than registered in QEMU's Meson test target.

## Not Implemented

- PSP/SBL firmware, authentication, decryption, and key services.
- Linux KVM guest execution (WIP), Linux VA-API / Vulkan Video decode, and
  Linux evdev/SDL gamepad input.
- Legacy geometry shaders, point/line rasterization, depth bias, HTILE, CMASK,
  FMASK, host-GPU tessellation.
- H.264 video decoding, online/network services, and broad commercial game
  compatibility.
