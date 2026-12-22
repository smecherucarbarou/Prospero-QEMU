# Status and limitations

**These sources alone do not boot the PlayStation 5 shell, and no game runs.**
The shell has been observed only in the private environment described below.

## What can be reproduced from this repository

These need only the build prerequisites. Device behavior is exercised by qtest
and by small authored guests, not by Sony software.

- Building QEMU v11.0.0 with the Prospero patches, devices and monitor plugin.
- PSP mailbox transport, SBL spawn/reply queueing, one-shot SHA.
- GPU SDMA, interrupt-ring and display-controller register behavior.
- Titania NVMe, virtual flash translation layer and open NAND interface.
- GPU command processor, compute and draw tests, in software and on Vulkan.
- HEVC decoding of self-made clips through the video decoder model (Windows).
- Audio coprocessor programs, audio jobs and the USB controller.
- Guest-program builds, and the SDMA encoder running in an authored guest.

## Observed in the private development environment only

These used locally held 13.20 system software, a secure-processor compatibility
layer and a few small patches to guest code in memory. None of them is in this
repository, so you cannot reproduce these results from it.

- The system software completed its initial setup and logged in a local user.
- The home screen, settings and control center were drawn in 4K through the
  Vulkan backend, at 25 to 30 frames per second. The guest clock ran at half
  speed, which makes 30 the highest possible rate. Host: 8 cores, Windows 11,
  WHPX, a mid-range NVIDIA GPU.
- The startup video was decoded and shown.
- Known problems: the guest resets the GPU while it powers off, some system
  services restart in a loop, and there is no sound.

## Not validated

- **GPU rendering.** The command processor, shader interpreter, SPIR-V
  translator and Vulkan draw path have not been compared with hardware. Surface swizzle equations, mip layout, DCC
  addressing, several format and opcode numbers and the tessellation inputs come
  from public AMD sources or inference.
- **C unit tests** under `prospero/qemu/tree/tests/unit/` are not registered in
  the QEMU build. `scripts/run-unit-tests.py` compiles and runs them against an
  existing build.
- **Linux builds** of the current sources have not been verified.

## Not implemented

- PSP/SBL firmware, authentication, decryption and key services.
- Legacy geometry shaders, point and line rasterization, depth bias.
- HTILE, CMASK and FMASK; host-GPU MSAA and tessellation.
- Sound output, working networking, H.264 and most audio codecs.
- Console hardware in general beyond what early boot and the tests exercise.
