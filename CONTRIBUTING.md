# Contributing to Prospero-QEMU

Thank you for your interest in contributing to Prospero-QEMU!

## Scope & Legal Boundaries

To keep this project safe, lawful, and reproducible for all contributors:

1. **No proprietary material:** Never commit, link to, or request copyrighted firmware images, decrypted/encrypted kernels, `.pup`/`.self`/`.sprx` binaries, cryptographic keys, or memory dumps.
2. **No authentication bypasses or decryption:** Contributions must not implement cryptographic decryption, signature forgery, or security-processor bypasses.
3. **Clean-room engineering:** Device models and patches must be authored from documented hardware specifications, clean-room observation, or synthetic test cases.

## Licensing Rules

Prospero-QEMU maintains clear license boundaries:

- **QEMU device models, patches, and plugins** (`prospero/qemu/tree/`, `prospero/qemu/patches/`, `qemu-overlay/`): Must be compatible with `GPL-2.0-or-later` and include an `SPDX-License-Identifier: GPL-2.0-or-later` header. Patches against upstream QEMU retain the license of the upstream file they modify.
- **Tooling, harnesses, GPU lab, synthetic guests, tests, and docs** (`prospero/*.py`, `prospero/boot/`, `prospero/native/`, `gpu/`, `guest/`, `ps5lab/`, `scripts/`, `tests/`, `docs/`): Licensed under the `MIT` License. Include `SPDX-License-Identifier: MIT` in new source files.

## Development Workflow

1. Do not hardcode local user paths, drive letters, or machine-specific directories. Use repository-relative paths or environment variables (`PROSPERO_QEMU`, `PROSPERO_KERNEL`, `MSYS2_ROOT`, `PS5LAB_TOOL_DIRS`, `PS5LAB_QEMU`).
2. Add synthetic unit tests or qtest cases for any new device behavior or helper logic.
3. Run the test suite before opening a pull request:

```bash
python scripts/run-tests.py
```

4. Clearly state in your pull request description which tests passed, which were skipped, and whether a QEMU build was exercised.
