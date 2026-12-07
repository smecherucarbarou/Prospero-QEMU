# Status and limitations

Prospero-QEMU does not boot the PlayStation 5 shell. **No VSH, no completed
native page flip, no graphical output from Sony software and no game execution
have been demonstrated.**

## What can be reproduced from this repository

These need only the build prerequisites. Device behavior is exercised by qtest
and by small authored guests, not by Sony software.

- Building QEMU v11.0.0 with the Prospero patches, devices and monitor plugin.
- PSP mailbox transport, SBL spawn/reply queueing, one-shot SHA.
- GPU SDMA, interrupt-ring and display-controller register behavior.
- Titania NVMe, virtual flash translation layer and open NAND interface.
- Guest-program builds, and the SDMA encoder running in an authored guest.

## Observed in the private development environment only

These used a locally held 07.00 kernel and a secure-processor compatibility
layer. Neither is in this repository, so you cannot reproduce them from it.

- The native kernel ran past early initialization into userland processes.
- The authored AV provider's display mode-set calls returned success from the
  native kernel.
- A diagnostic buffer was allocated, registered and submitted for flip through
  native interfaces. The flip stayed pending and the captured frame was black.

## Not validated

- **GPU rendering.** The command processor, shader interpreter, SPIR-V
  translator and Vulkan draw path have not been validated against native PS5
  workloads or against hardware. Surface swizzle equations, mip layout, DCC
  addressing, several format and opcode numbers and the tessellation inputs come
  from public AMD sources or inference.
- **Performance** has not been measured. Each Vulkan draw waits for the GPU,
  surfaces are detiled on the CPU and shaders are retranslated per draw.
- **GPU unit tests** under `prospero/qemu/tree/tests/unit/` are not registered
  in the build or run by the test runner. The RDNA (10 cases) and tessellation
  (2 cases) tests pass when compiled by hand; the command-processor test has not
  been run.
- **Linux builds** of the current sources have not been verified.

## Not implemented

- PSP/SBL firmware, authentication, decryption and key services.
- Legacy geometry shaders, point and line rasterization, depth bias.
- HTILE, CMASK and FMASK; host-GPU MSAA and tessellation.
- Audio, working networking, video codecs.
- Console hardware in general beyond what early boot and the tests exercise.
