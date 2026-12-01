# Isolated boot-continuation integration

This iteration runs on `experimental/boot-continuation` in
`build/boot-continuation`, created from `0a3785f`.
The reference worktree remains on that commit. Local junctions reuse its
original kernel research directory, third-party tools and QEMU binary.
The new worktree owns its generated loader builds, logs and runtime captures.

`run-mpbs-lab.py --sony-tmr-contract-probe` attaches the existing TMR policy
to the verified Sony VMMCALL observation. The flag defaults off.
`experimental_hv.sony_probe.compare_tmr_contract` reuses the established
call-site validation, dispatcher discovery, memory-manager allocations,
paging census and `TmrState` representation. It records an unsupported
transaction state in host evidence and leaves the descriptor and mailbox
lifecycle at their observed pre-submission state.

The same `tmr.contract()` description is recorded by the authored guest
runner. A fresh sequential ID 1/ID 6 guest completed ten VMEXIT/resume
pairs. Its physical snapshots and raw RSP replay passed independent
verification with that exact policy.

The original Sony QEMU run reached `FFFFFFFF80DC24DF`, CR3 `14575000`,
with the reference stop registers. The ID and alignment match the lab
policy, while the selector, allocation addresses, interval size, ownership,
active-table exclusion and SVM exit requirements remain unsatisfied.
The requested range contains 141 active paging pages, including the current
root. The separate memory audit verifies RAM backing for the 56 KiB
unassigned tail. Allocation ownership for that tail remains unresolved.

The bridge applies zero guest writes, register changes or service results.
The original VMMCALL was unattempted. Native pmap has yet to return and
SYSINIT remains beyond the captured frontier. This run independently
verifies a suffix of 131 original instructions, with a passively checked
prefix and excluded native batch events. The earlier continuous 72,356
baseline and separate 72,372 subset retain their original scopes.

The exact missing platform behavior is the ID 1 `0x14` transaction over
`[14550000,165F0000)`, followed by real `0x75` mailbox completion and
descriptor status, including any required ownership/translation effects and
`0x15` compensation. The smallest next evidence task is a paired read-only
platform capture of those effects and their failure path.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-hv-integration-probe --sony-tmr-contract-probe --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 --output runs/reproduce-boot-continuation --max-steps 4096 --timeout 180
```

Use a fresh output directory. The source snapshot, complete original QEMU
capture, controlled-guest capture and independent verification are retained
under `evidence/boot-continuation`. Validation passed 12 focused tests and
538/538 full regressions with QEMU enabled.


## Native storage / SceSysCore continuation (2026-12-01 session)

Branch `prospero/standalone`, `--smp 16`. Baseline: `ce91583`, `af35de3`, `3e221d9`.

### Runtime-verified (evidence under ignored `runs/`, not deleted)
- Ring-3 native `libkernel.sprx` + `libSceLibcInternal.sprx` execute (`runs/ring3-init-10`, `runs/mp4-a53mm-03`): AuthMgr HLE plaintext segment copy (`sbl_hle.c`), PT_SCE_PROCPARAM + SceLibcParam in `prospero/native/mkdyn_init.py`; `_malloc_init()` succeeds; ~116-125 exceptions, no user-mode crash.
- MP4/A53MM: IOMMU DMA base `0x50000000`; param block `0x507ffc00` (magic `0x113cb55300000290`); a53mm ring config `0x50800000` (magic `0xfedcba98`), response ring `0x50c00000` (shift 9), write ptr `0x50c08050`. `mp4_fw.c` answers the BAR2+0xcf000 doorbell with a ready message (word0 `0x4`, wp=1) and MSI vector 2; MP4 now exposes 4 MSI vectors. UART: `[A53MM] MM controller is ready.` and state INITIALIZING_DEV(1) -> DORMANT(2); no `_a53mm_lock` timeouts in 45 s (`runs/mp4-a53mm-03`).
- AJM PCI `1022:13eb` at `20:00.4` (`machine.c`) removes the `ajmMemoryExtendedMemoryHandler` (`0xffffffff8089378d`, softc `0xffffffff841aa2a8`) NULL-deref, Fatal trap 12.
- Titania UART: `uart_pci_probe` (`0xffffffff80c97180`) needs `104d:90ec`, subsystem `104d:9103`, revision 1 (pci_id table `0xffffffff81032470`, "Titania UART0"). Adding the subsystem IDs to the glue function (`titania_glue.c`) gives, in `runs/uart-console-01/console.log`: `uart0: <Titania UART0> on pci1` / `uart0: uart_bus_attach`. Same run: `ada0` 264MB, `usbus0` 5.0Gbps, `uhub0` 8 ports, mountroot `exfatfs:md0`, `WARNING: corrupted eh_frame_hdr or eh_frame in /mini-syscore.elf`; stop=wall-timeout, no panic.
- PID 1 execution frontier (`runs/uart-trace-01`, `runs/uart-trace-02`, `--smp 16`):
  - `cninit` (`0xffffffff80cd5210`, `t=0.639`) calls `0xffffffff80825150` (`t=0.643`, `rdi=0xffffffff81c90b7c`), initializing `constty_name` (`0xffffffff84087818 = 0xffffffff81c90b7c`) and `constty` (`0xffffffff84087820 = 0xffffafe1097e2a00`); tty list head `0xffffffff826df660 = 0xffffafe109954c00` (non-empty).
  - `WARNING: corrupted eh_frame_hdr or eh_frame in /mini-syscore.elf` is incidental: PID 1 loads, RTLD resolves `libkernel.sprx` (base `0x815dc8000`) and `libSceLibcInternal.sprx`, and PID 1 enters `libkernel+0x3e960`.
  - Full `syscall`/`sysret` trace shows 62 syscalls total starting at `t=22.051`. Syscall #21 is `setsid` (`#147`, `libkernel+0x3e9a1` -> `0xffffffff804f90e0`), which fails (`CF=1`, `EPERM`) inside `priv_check(td, 0x2a8)` (`0xffffffff80c9a970` -> `priv_check_cred` `0xffffffff80c9a7d0` -> `prison_priv_check` `0xffffffff80d8b780`, requiring `prison0` + `cr_uid == 0`).
  - `cnopen` (`0xffffffff808265c0`) has 0 hits: `libkernel` jumps immediately to `0x3ed40` (`_thr_assert`) before `revoke`/`open("/dev/console")` (`0x3e9b6`/`0x3e9d1`), issues 40 `write` (`#4`) calls (all failing `CF=1`, no open fd), and terminates via syscall `#601` (`0xffffffff80e47990`).
- Native USB 3.0 Mass Storage (`umass0` -> `da1`, `runs/xhci-fix-01`, `runs/da1-io-01`, `--smp 16`, no panics):
  - Traced EP0 `GET_DESCRIPTOR` timeout (`runs/xhci-trace-01..03`): PS5 FreeBSD `xhci` submits `TR_SETUP` + `TR_DATA` (`cycle=1`) while `TR_STATUS` (`0x1009c000`) still has `cycle=0`. QEMU's `xhci_ring_chain_length` bundled all three stages and returned `-2`, deadlocking EP0.
  - Fixed in `prospero/qemu/patches/0016-xhci-split-control-td.patch` (`xhci_ring_chain_length` returns positive length when a complete Setup/Data TD precedes an inactive TRB, guarded by `wLength == 0 || control_has_data` so Setup with `wLength > 0` never dispatches without its Data TRB; `xhci_fire_ctl_transfer` executes Setup/Data-only TDs and completes standalone `TR_STATUS` TDs).
  - Verified console output (`runs/xhci-fix-01`): `ugen0.2: <QEMU, QEMU USB HARDDRIVE, ...>(VID=0x46f4 PID=0x0001 depth=1 port=1 speed=SS) at usbus0`, `umass0: SCSI over Bulk-Only`, `umass0:2:0: Attached to scbus2`, `da1 at umass-sim1 bus 1 scbus2 target 0 lun 0`, `da1: 264MB (540672 512 byte sectors)`.
  - Verified real USB MSD control/short-packet/SCSI block I/O (`runs/da1-io-01`, `-trace usb_msd_*`): `usb_msd_maxlun 0`, `INQUIRY` (36 B), `REPORT LUNS` (16 B), `VPD` (255/252 B), `TEST UNIT READY` (status 2) -> `REQUEST SENSE` (`252/252 (scsi 18)` short packet), `READ CAPACITY(16)` (32 B), and `READ(10)` (`512`, `1024`, `512` B — GEOM tasting), all completing with `status 0`.
- Root mount, `ada0` `ENOENT`, and `libSceGnmDriver_sys.prx` investigation (`runs/da1-mount-01..04`, `runs/ada0-mount-01..02`, `runs/ada0-trace-01`):
  - On-disk format audit: `build/md0-dyninit.img` is FAT12 (`SCEI`, `bps=512, spc=8, tot16=12288`); `build/usb-system.img` and `build/sata0-system.img` are raw unpartitioned FAT32 (`MSDOS5.0`, `bps=512, spc=8, tot32=540672, spf32=528`). Both `exfatfs` (`vfsops 0xffffffff834f0e60`, `exfatfs_mount 0xffffffff804dd070`) and `msdosfs` (`vfsops 0xffffffff831be410`, `msdosfs_mount 0xffffffff80c8b8c0`) are compiled into the kernel.
  - `ada0` `ENOENT` root cause (`runs/ada0-trace-01`, `-trace ahci_*`): `exfatfs_mount` calls `namei(from)` at `0xffffffff804dd14a` (during `mountroot`, `/` is `devfs`, so `md0` succeeds without `/dev/`). `exfatfs:ada0` hit `exfatfs-mount-entry` (2 hits: `ada0`, then `md0`) but `exfatfs-namei-ok` (`0xffffffff804dd15d`) only hit once (for `md0`). AHCI trace showed only the 512 B `IDENTIFY DEVICE` DMA transfer on `ada0` and zero GEOM tasting sector reads — PS5's `ada0` does not register `/dev/ada0` in `devfs` (unlike `da1`, which completes real `READ(10)` GEOM tasting).
  - `--kenv vfs.root.mountfrom=exfatfs:da1` / `exfatfs:/dev/da1` is honored by `vfs_mountroot_conf0` (`0xffffffff80e35550`), but `usbus0`/`umass0`/`da1` attach asynchronously ~1.5 s after `mountroot` (even with `vfs.mountroot.timeout=15` and `kern.cam.boot_delay=5000`), so `mountroot` falls back to `exfatfs:md0`.
  - Native `/system` mount from `/dev/da1` therefore depends on PID 1 reaching `nmount(2)` after `da1` attaches, which is currently blocked by the PID 1 `setsid()` `priv_check(td, 0x2a8)` `EPERM` credential requirement.
  - `libSceGnmDriver_sys.prx` metadata audit: `PT_DYNAMIC` + raw `.dynstr` of original unwrapped `manu_700_system/priv/lib/libSceComposite.sprx` confirms `DT_NEEDED` = `libSceGnmDriver_sys.prx` importing two distinct library names (`libSceGnmDriver` and `libSceGnmDriver_sys`); `libSceGnmDriver.sprx` only exports `libSceGnmDriver` (17/48 NID overlap with `libSceComposite`). Not exported by the kernel or `libSceSysmodule.sprx`, and no `libSceGnmDriver_sys.sprx` exists in `manu_700_system`, `system`, `preinst`, or `system_ex`.
- xHCI split control-transfer regression suite (`prospero/tests/test_xhci_split_control.py`, commit `bb79e13`): 5/5 passing in 2.8 s over QEMU `-accel qtest` (`qemu-xhci` + `usb-storage`), covering ordinary 3-stage bundled transfers, split 3-stage transfers with delayed Status stage, delayed Data stage (`wLength > 0` guard), zero-length 2-stage split transfers (`SET_CONFIGURATION`), and error completion (`CC_STALL_ERROR`).
- MP4 / A53IO / SSDD hardware modeling (`prospero/qemu/tree/hw/i386/prospero/mp4_fw.c`, `prospero/tests/test_mp4_a53io.py`, `runs/a53io-probe-01..02`, `runs/mp4-a53io-boot-03`):
  - Reverse-engineered the native PS5 A53IO protocol directly from the kernel (`a53io_load` `0xffffffff807c754e`, `a53io_enable_ctrlr` `0xffffffff807c18b0`, `mp4_a53io_update_mailbox` `0xffffffff80a03b20`, `a53io_ariel_ring_init` `0xffffffff80b79230`, `a53io_ctrlr` `0xffffffff806170a0..0xffffffff806212c0`, `oring` consumer `0xffffffff807d62b0`):
    - During early kernel boot, `a53io_load` attaches with the in-kernel `fake a53io ctrlr` vtable (`0xffffffff82e34be8`); switching to the real MP4 hardware vtable (`0xffffffff82e340b0`) and calling `SetupFlashDevice` (`0xd1`) happens in `a53io_enable_ctrlr` via `/dev/a53io` ioctl (`0xffffffff807c9df2`/`0xffffffff802b5be9`) from userspace after `mountroot`, and `ssdd_start` (`0xffffffff80d05680`) is invoked from storage/BFS init (`0xffffffff80e56114`).
    - Hardware interface on MP4 PCI `20:00.5` BAR2: `+0xee000`/`+0xef000` (regs `0x2e`/`0x2f`) deliver the 64-bit IOVA of the `0x8c0`-byte TLV boot config (`type 0x11` = up to 26 `uint32_t`-word input rings, `type 0x12` = 32-byte-entry output ring, `+0x18` u16 = `mbx_reg`). Doorbells are `+0xc0000 + (mbx_reg << 12)`.
    - Implemented in `mp4_fw.c` backed by `-drive if=none,id=a53io-ssd` (with read-only fallback to `titania-nvme`): TLV boot-config parsing, Boot Complete event (`qw0=0x4`) + `*oring.ptr_iova` update + MSI vector 1 (`prospero_regfn_msi(d, 1)`), ring-0 `SetupFlashDevice` (`0x51`) / `Shutdown` (`0x52`), rings 2..7 64 KiB DMA block read (`0x10`) and write (`0x50`), and error completions (`type=1`, `status=0x80|0x3f`) for out-of-bounds or unhandled opcodes.
  - Verified with `prospero/tests/test_mp4_a53io.py` (6/6 passing, 11/11 combined with `test_xhci_split_control.py` in 8.4 s against live `-machine prospero` + synthetic 2 MiB disk fixture): validates MSI vector 0 (`0x54`) and MSI vector 1 (`0x55`) delivery in LAPIC IRR, A53IO TLV boot config, ring-0 admin commands, exact 64 KiB DMA block reads/writes/readback, and error completions.
  - Full-system boot regression check (`runs/mp4-a53io-boot-03`): confirms `fake a53io ctrlr is loaded.`, `a53io driver is loaded.`, `a53io write throttling is ready`, `[A53MM] MM controller is ready.`, `usbus0`/`uhub0` without MP4 regressions.

- PID 1 credential & console frontier RESOLVED (`414a2a2`, `fedc423`, `runs/ucred-fix-01`, `runs/ucred-trace-01`, `runs/uart-console-fix-01`, `runs/pid1-post-console-01`, `--smp 16`):
  - Root cause of both `This doesn't have system ucred /mini-syscore.elf` (`EXECFAIL 8`, `0xffffffff808ced25` -> `0xffffffff808cf22e`) and PID 1 `setsid()` `priv_check(td, 0x2a8)` `EPERM` (`0xffffffff80c9a7d0` -> jump table `0xffffffff81854408` -> `0xffffffff80c9a8a0` -> `sceSblACMgrIsSystemUcred` `0xffffffff8080a280`):
    - `proc0_init` (`0xffffffff8074c81c`) legitimately initializes PID 1's `ucred` with `cr_prison = &prison0`, `uid/gid = 0`, and `cr_sceCaps[0] |= 0x4000000000000000` (bit 62 = system ucred). Because `suser_enabled` (`0xffffffff845ac7e0`) is 0, UID 0 alone never grants privileges; `priv_check_cred` checks `cr_sceCaps[0]` bit 62.
    - During `do_execve`, `_exec_self_imgact` (`0xffffffff805d0033`) -> `self_pager_is_loadable` (`0xffffffff80827d30`) -> `sceSblAuthMgrIsLoadable2` (`0xffffffff804e4280`) -> `isLoadable` (`0xffffffff80581d90`) sends AuthMgr `subcmd 0x16` with `path_id` (`9` for `/mini-syscore.elf`), `is_elf=1`, `dev_mode=1`, `old_auth_pa` (caller's `0x88`-byte `ucred+0x58`), and `new_auth_pa` (`old_auth_pa+0x88`), then copies `0x88` bytes from `new_auth_pa` into `imgp+0xc8`.
    - `sbl_hle.c` previously acknowledged `subcmd 0x16` without writing `new_auth_pa`, zeroing `imgp+0xc8` so `do_execve` (`0xffffffff808ce8c4`) cleared bit 62 and demoted `cr_uid`/`cr_ruid`/`cr_svuid`/`cr_rgid`/`cr_svgid` from `0` to `1`.
    - Fixed in `sbl_hle.c` (`414a2a2`): for plaintext ELFs in dev/manu mode (`is_elf == 1 && dev_mode == 1`), copy the caller's existing `0x88`-byte `auth_info` verbatim from `old_auth_pa` to `new_auth_pa`; refuse SELFs or non-dev-mode requests. Verified (`runs/ucred-trace-01`): `AuthMgr IsLoadable` preserves `caps0=0x4000000000000000`, `sys-setsid-priv-ok` (`0xffffffff804f9109`) hit=1, `sys-setsid-ok` (`0xffffffff804f91bd`) hit=1, and `cnopen-entry` (`0xffffffff808265c0`) hit=1.
  - Root cause of subsequent `open("/dev/console")` `ENXIO` (`cnopen-enxio` `0xffffffff80826688`):
    - `uart_cpu_getdev` (`0xffffffff80c60920`) sets `sysdev->bas` to `DMAP + 0xc1010100` (`0xffffffff808c4520`), whereas Titania UART0 allocates `titania_glue` (`40:00.1`) `BAR4 + 0x1010100` (`0xffffffff80a2c380`). Because `loader.S` placed bus `0x40` BARs at `0xe8000000`, `uart_cpu_eqres` (`0xffffffff80c60900`) never matched `sysdev`, leaving `cn_name = "uart"` instead of `"ttyu0"`.
    - Fixed in `loader.S` + `titania_glue.c` (`fedc423`): place `40:00.1` BAR4 at `0xc0000000` (so `BAR4 + 0x1010100 == 0xc1010100`), remaining bus `0x40` BARs from `0xc2000000`, and alias `prospero-titania` at `BAR4 + 0x1010100`.
    - Verified (`runs/uart-console-fix-01`, `runs/pid1-post-console-01`): UART prints `uart0: console (230400,n,8,1)`, `cnopen-matched-tty` hit=1, `cnopen-ok-tty` hit=1, PID 1 advances from 64 to 4,144 syscalls (`setsid`, `revoke`, `open("/dev/console")`, `sysarch`, `sigaction`, `sigprocmask`, `dynlib`, `sysctl`, `getpid`, and 4,092 `_umtx_op` calls at `libkernel+0x38c`).
  - Regression check: 11/11 passing (`prospero.tests.test_mp4_a53io` + `prospero.tests.test_xhci_split_control` in 7.9 s).

- Post-console Ring-3 page fault (`CR2 = 0x7ef45bf88`) & PID 1 `init_mount_dyn._start()` / `/system` mount frontier RESOLVED (`runs/pfault-diag-04`, `runs/pfault-diag-06`, `runs/pfault-fixed-01..03`, `runs/ring3-start-01..03`, `runs/syscore-exec-01..02`, `--smp 16`):
  - **Root cause of `CR2 = 0x7ef45bf88` Ring-3 fault loop**:
    - Trapframe capture at unresolved user PF dispatch (`0xffffffff80628fef`, `runs/pfault-diag-04`, `runs/pfault-diag-06`): `tf_rip = 0x815e03e1a` (`libkernel.sprx+0x3be1a`: `callq *%rdx` inside `mutex_init_body`, `%rdx = 0x8015be8b0` = `libSceLibcInternal.sprx+0x68b0` `calloc`), `tf_rsp = 0x7ef45bf90`, `CR2 = 0x7ef45bf88` (`tf_rsp - 8`), `tf_err = 0x6` (`PGEX_U | PGEX_W`), `trap_pfault` returning `SIGBUS` (`0xa`). User stack mapping in `info mem` is `0x7ef45c000..0x7ef65c000` (2 MiB, completely exhausted); PID 1 ignores uncaught fatal signals in FreeBSD/Prospero, so `doreti` repeatedly returns to `0x815e03e1a`.
    - Stack trace (`0x7ef65bb58..0x7ef45c000`) and globals (`0x8016ebcf0 = 0`, `0x8016ebe78 = 1`, `0x8016ebec0 = 0x8016eb978`): during `libSceLibcInternal.sprx` `module_start` -> `libc_init` (`+0x100`) -> `"SceLibcI_Atexit"` (`+0x17200`), `scePthreadMutexInit` calls `calloc(1, 0x50)` -> `mspace_malloc(default_mspace)` -> `scePthreadMutexLock(&default_mspace->mutex)` (`0x8016ebcf0`). Because `default_mspace->mutex` was `0`, `libkernel` treated it as a static initializer (`init_static` `+0x3c5e0`) -> `mutex_init_body(..., calloc)` -> `calloc(1, 0x50)` -> infinite recursion overflowing the 2 MiB stack.
    - Static disassembly of `libSceLibcInternal.sprx+0xd511..+0xd578` revealed why `default_mspace->mutex` was uninitialized: `mkdyn_init.py` wrote `SceLibcParam` with `size=0x40, version=2, mode=1`, which took `cmpl $0x6, %eax; jb 0xd738`, skipping `0xdf80` (`scePthreadMutexInitForInternalLibc`). Real 7.00 `SceSysCore.elf` uses `SceLibcParam` `size=0xa8, version=0xe, mode=0`.
    - Note on preceding 4,092 `_umtx_op` calls: all returned `rax = 0` (normal initialization). Note on SMP: `--smp 1` panics during early SMP sysinit (`runs/pfault-diag-02`); 7.00 kernel requires `--smp 16`.
  - **Subsequent native startup blockers resolved en route to `init_mount_dyn._start()` and `/system` mount**:
    1. `libSceSysmodule.sprx` (`runs/pfault-fixed-03`): after `libSceLibcInternal.sprx` initialized cleanly with zero page faults, `libkernel.sprx+0x32305` called `sceKernelLoadStartModule("/system/common/lib/libSceSysmodule.sprx")` and aborted with `SCE_KERNEL_ERROR_ENOENT` (`0x80020002`). Staging `libSceSysmodule.sprx` (222 KiB, dynlib-data `8bf8.bin` already in `dynlibdata-syscore`) into `build/md0-dyninit-stage/system/common/lib/` resolved it.
    2. `sys_dynlib_get_info` kernel NULL-deref (`runs/ring3-start-01`, `runs/ring3-start-02`): `Fatal trap 12` at `0xffffffff805941a1` (`CR2 = 0x8`). With 3 mapped `PT_LOAD` segments and no `PT_GNU_RELRO`, the 7.00 kernel took the 3-segment PS4 path (`0xffffffff8059414d`) and dereferenced `obj->relro_seg` (`+0x58` = NULL). Updating `prospero/native/mkdyn_init.py` to the standard 4-segment PS5 7.00 layout (`PF_X`, `PF_R`, `PF_R|PF_W` + `PT_GNU_RELRO`, `PF_R|PF_W` `.data`) eliminated the kernel panic (`runs/ring3-start-03`).
    3. Non-PIC `.rodata`/`.data.rel.ro` pointer tables in `prospero/native/init_mount_dyn.c` (`runs/ring3-start-03`, `runs/syscore-exec-01`): `mkdyn_init.py` discards `.rela*`, so static pointer arrays (`devs[]`, `candidates[]`) left unrelocated zero-based pointers (`CR2 = 0x4101`). Replacing them with pure RIP-relative helpers reduced `.data` to 4 bytes (`g_con_fd`).
  - **Runtime verification (`runs/syscore-exec-02`, `--smp 16`, 50 s)**:
    - `exceptions = 212` (down from `196,000` -> `212` total; **zero** Ring-3 faults, **zero** kernel panics), `sys-setsid-ok` hit=1, `cnopen-entry` hit=3, `exfatfs-mount` hit=2 (`md0` + `init_mount_dyn._start()` mounting `exfatfs:/dev/da1` onto `/system`).
    - `prospero/run.py`: `--break` now passes `cpu-index` from GDB `T05thread:XX` to QMP `human-monitor-command` so SMP breakpoint inspection targets the stopping vCPU.
  - **Regression suite**: Added permanent test `prospero/tests/test_mkdyn_init.py` validating `ET_SCE_DYNEXEC`, W^X, 16 KiB alignment, 4-segment + `PT_GNU_RELRO` layout, `.data <= 8 B`, and `SceProcParam`/`SceLibcParam` invariants. Combined suite: **12/12 passing** (`test_mp4_a53io` + `test_xhci_split_control` + `test_mkdyn_init` in 9.0 s).

- Titania UART0 TX-empty IRQ, native `msdosfs` `/system` mount, and `SceSysCore.elf` execution frontier (`runs/msdosfs-syscore-01`, `runs/syscore-boot-01..02`, `runs/syscore-where-01`, `--smp 16`):
  - **Titania UART0 userspace TTY TX-empty IRQ RESOLVED (`prospero/qemu/tree/hw/i386/prospero/titania.c`, `titania_glue.c`, `prospero/tests/test_titania_uart.py`)**:
    - Disassembly of `uart_pci_attach` (`0xffffffff80a2c380`), `uart_titania_probe` (`0xffffffff806f0b60`), `uart_titania_transmit` (`0xffffffff806f0cf0`), `uart_titania_ipend` (`0xffffffff806f09d0`), and `tpcie` MSI setup (`0xffffffff805390ea..0xffffffff805391de`) established the exact hardware contract:
      - `0x48`-byte MMIO window at `40:00.1` `BAR4 + 0x1010100..0x1010147`, 128-byte TX FIFO (`sc_txfifosz = 0x80`).
      - `+0x0c` status bits: `RXEMPTY` (`0x1000`), `TXIDLE` (`0x0020`), `TXEMPTY` (`0x2000`), `TXFULL` (`0x0800`).
      - `+0x08` bit 6 (`0x40`, `TX_IDLE_IE`): asserted after burst write; `uart_titania_ipend` clears bit 6, polls `+0x0c & 0x2000`, and returns `SER_INT_TXIDLE` (`0x100000`).
      - `tpcie` programs its BAR4 MSI router (`+0x0120200 = 0x33`, `+0x0120204 = 0xfeeff000`, `+0x0120208 = 0`, `+0x0120210 = 0xc0`, `+0x0120228 = 0x8` -> vector `0xc8`) rather than standard PCI config MSI.
    - Updated `titania.c` (256-byte TX FIFO, `TXFULL` at 128, `+0x0c` status bits, `sysbus_init_irq` on `tx_count == 0 && (config & 0x40)`) and `titania_glue.c` (wired UART0 IRQ 0 to BAR4 MSI router with `(uint64_t)(uint32_t)` zero-extension + PCI MSI fallback).
    - Runtime verification (`runs/msdosfs-syscore-01`, `runs/syscore-boot-02`, `runs/syscore-where-01`): `uart-tx` hit=28–30, `uart-intr` hit=347–357, full `[RING3-INIT]` TTY output streams cleanly with zero TX overruns or truncation.
    - Added permanent qtest regression suite `prospero/tests/test_titania_uart.py` (4/4 passing); combined suite **16/16 passing** (`test_titania_uart` 4/4, `test_mp4_a53io` 6/6, `test_xhci_split_control` 5/5, `test_mkdyn_init` 1/1 in 10.95 s).
  - **`/system` FAT32 mount, directory enumeration, `stat`, `open`, byte-exact read, and native `execve("/system/sys/SceSysCore.elf")` RESOLVED (`prospero/native/init_mount_dyn.c`, `runs/msdosfs-syscore-01`, `runs/syscore-boot-02`, `runs/syscore-where-01`)**:
    - Verified `build/usb-system.img` is a valid unpartitioned FAT32 image (`OEM=MSDOS5.0`, `bps=512`, `spc=8`, `rootc=3778`, `FAT[3778]=0x0fffffff`) containing `common/`, `priv/`, and `sys/SceSysCore.elf` (`1,565,564` bytes). `exfatfs` `_read_directory_entries` rejected its root cluster with `invalid cn[0xfffffffe] at offset[0]`, whereas the kernel's native `msdosfs` driver (`msdosfs_mount` `0xffffffff80c8b8c0`) supports FAT32 natively.
    - Updated `prospero/native/init_mount_dyn.c` to mount `/dev/da1` via `msdosfs` (with `exfatfs` fallback), enumerate `/system` via `getdents`, `stat` + read 64 bytes of `/system/sys/SceSysCore.elf`, and call `execve`.
    - Runtime evidence (`runs/msdosfs-syscore-01`, `runs/syscore-boot-02`, `runs/syscore-where-01`, `--smp 16`):
      - `[RING3-INIT] Raw sector 0 read ret=512 sig=0x00000000000055aa oem=MSDOS5.0`
      - `[RING3-INIT] nmount msdosfs:/dev/da1 -> /system ret=0` (`msdosfs-mount` hit=1)
      - `[RING3-INIT] getdents /system bytes=68 entries: . .. common priv sys`
      - `[RING3-INIT] probe /system/sys/SceSysCore.elf stat=0 size=1565564 fd=4 read=64 hdr0=0x09010102464c457f` (exact ELF64 FreeBSD header `7f 45 4c 46 02 01 01 09` and exact byte size `1,565,564`)
      - `[RING3-INIT] execve /system/sys/SceSysCore.elf` (`do-execve` hits=2): AuthMgr HLE approves `SceSysCore.elf` (`1d898.bin`, preserving `caps0=0x4000000000000000`), `libkernel.sprx` (`15a48.bin`), and `libSceLibcInternal.sprx` (`31368.bin`); `runs/syscore-boot-02` runs 120 s (`icount=13,622,724,997`, `exceptions=310`, zero panics).

- Per-context AuthMgr HLE & `SceSysCore.elf` `SceRegMgr` stall frontier (`runs/syscore-diag-01..03`, `runs/syscore-regmgr-02`, `runs/syscore-where-02`, `runs/syscore-repro-1..3`, `--smp 16`):
  - **Per-context AuthMgr HLE (`prospero/qemu/tree/hw/i386/prospero/sbl_hle.c`, `prospero/tests/test_sbl_authmgr_ctx.py`)**:
    - Disassembly of `sceSblAuthMgrVerifyHeader` (`0xffffffff80581f70` -> `0xffffffff805821aa`), `sceSblAuthMgrLoadSelfBlock` (`0xffffffff80582850` -> `0xffffffff8058296d`), and `sceSblAuthMgrSmFinalize` (`0xffffffff80581ca0` -> `0xffffffff80581cfb`) established the exact wire offsets:
      - `subcmd 1` (`verifyHeader`): writes `u32 ctx_id` at `msg + 0x34` (payload `+0x1c`, saved by kernel at `self_ctx + 0x1c`).
      - `subcmd 6` (`loadSelfBlock`): `u32 seg` at `msg + 0x54`, `u32 blk` at `msg + 0x58` (previously misread as `u64`, which would have been corrupted by `ctx_id << 32`), and `u32 ctx_id` at `msg + 0x5c`.
      - `subcmd 5` (`finalize`): `u32 ctx_id` at `msg + 0x20`.
    - Replaced the single global `dynlib_blob` / `dynlib_seg_index` in `sbl_hle.c` with a `QemuMutex`-protected 64-slot `AuthMgrCtx` table (`GOnce`-initialized) providing per-context `dynlib_blob` ownership, lookup by `ctx_id`, and slot reclamation on `finalize`, while preserving honest refusal of encrypted SELFs (`54 14 f5 ee`).
    - Added deterministic concurrency regression suite `prospero/tests/test_sbl_authmgr_ctx.py` (3/3 passing: interleaved concurrent `verifyHeader`/`loadSelfBlock`, `finalize` isolation + 80-cycle slot reclamation, and encrypted SELF refusal); combined regression suite **19/19 passing** (`test_sbl_authmgr_ctx` 3/3, `test_titania_uart` 4/4, `test_mp4_a53io` 6/6, `test_xhci_split_control` 5/5, `test_mkdyn_init` 1/1).
    - **Finding on intermittent `digest_dynamic1` `EFAULT` (`0xe`)**: still reproduced once (`runs/syscore-repro-1`) on `libkernel.sprx` even with per-context AuthMgr HLE, **before** `loadSelfBlock` was ever requested for `seg=8` (`PT_SCE_DYNLIBDATA`). This disproves cross-context `sbl_hle.c` `dynlib_blob` contamination as the cause and narrows it to an upstream `copyin(&pltgot[3])` / `self_pager` / `msdosfs` race.
  - **`SceSysCore.elf` stall after AuthMgr `seq=0xec` RESOLVED (`prospero/native/init_mount_dyn.c`, `runs/syscore-diag-01..03`, `runs/syscore-regmgr-02`, `runs/syscore-where-02`, `runs/syscore-repro-3`)**:
    - Kernel inspection of `initproc` (`0xffffffff83e44620` -> `0xffffafe1097be670`) and PID 1 (`td = 0xffffafe1097c0000`, `p_comm = "SceSysCore.elf"`, `td_pcb = 0xffffff800a537a40`) showed PID 1 was **not** stalled in RTLD: it had entered Ring 3 and invoked **syscall #532 (`0x214` = `sys_regmgr_call`, `op = 0x19`)**, sleeping (`td_state = 2` `TDS_INHIBITED`) on `td_wchan = 0xffffffff845ace50`, `td_wmesg = "SceRegMgr"` (`0xffffffff8126d3b0`) with a 30 s guest-time timeout (`0x7530 ms`).
    - Disassembly of `regmgr_readynvs` (`0xffffffff80cad220`), `regmgr_init_nvs` (`0xffffffff80ca3b50`), and `sys_regmgr_call` (`0xffffffff80ca9eb0`..`0xffffffff80caaa3c`) showed that early boot advances `regmgr_state` (`0xffffffff845acc78`) to `3` while leaving `regmgr_initialized` (`0xffffffff845ace50`) = `0`. Native `mini-syscore.elf` initializes `SceRegMgr` by calling `sys_regmgr_call(0x37, 0, &out_err, buf, 0)` (with non-NULL `&out_err` required at `0xffffffff80ca9ee3`), which transitions `regmgr_state` to `7`, sets `regmgr_initialized = 1` (`0xffffffff80ca5be3`), spawns `SceRegMgrHdd`, and wakes `"SceRegMgr"`.
    - Updated `prospero/native/init_mount_dyn.c` to invoke `sys_regmgr_call(0x37, 0, &rm_err, rm_buf, 0)` prior to `execve("/system/sys/SceSysCore.elf")` and rebuilt `build/init-mount-dyn.elf`, `build/md0-dyninit.img`, and `build/kernel-manu8202-dyninit.elf`.
    - **Reproducibility matrix across independent `--smp 16` boots** (3 clean passes):
      - `runs/syscore-regmgr-02` (70 s): **PASS** — `sys_regmgr_call(0x37) ret=0 err=0x0`, `regmgr-wakeup` hit=1 (`0xffffffff845ace50 = 1`), `td_wchan = 0`, `icount = 8,878,405,600`, `exceptions = 310`, zero panics.
      - `runs/syscore-where-02` (48 s): **PASS** — `regmgr-wakeup` hit=1, `td_state = 1` (`TDS_RUNQ`, `td_wchan = 0`), active CPUs fault-handling `SceSysCore.elf` user addresses.
      - `runs/syscore-repro-3` (65 s): **PASS** — `sys_regmgr_call(0x37) ret=0 err=0x0`, `regmgr-wakeup` hit=1 (`0xffffffff845ace50 = 1`), `td_wchan = 0`, `icount = 7,899,331,860`, `exceptions = 311`, zero panics; AuthMgr finalized `ctx_id=1..7, 9, 11` while keeping `SceSysCore.elf` (`ctx=8`), `libkernel.sprx` (`ctx=10`), and `libSceLibcInternal.sprx` (`ctx=12`) isolated; PID 1 kernel stack at timeout in `ast()` (`0xffffffff807056c8` -> `0xffffffff80773034`) handling signal `0x11` (`SIGSTOP`) on return to user RIP `0x81e946667`.
      - `runs/syscore-repro-1` (50 s): hit intermittent `digest_dynamic1` `EFAULT` (`0xe`) on `libkernel.sprx` before `loadSelfBlock` for `seg=8`.
      - `runs/syscore-repro-2` (50 s): slow early TCG boot (`exceptions = 40`, did not reach `do-execve` within 50 s; `--timeout 65` gives reliable headroom).

### Unresolved blockers
1. `SceSysCore.elf` post-`SceRegMgr` progression (`runs/syscore-repro-3`): after `SceRegMgr` wakes up (`0xffffffff845ace50 = 1`, `td_wchan = 0`), PID 1 executes past `sys_regmgr_call(0x19)` and reaches `ast()` (`0xffffffff807056c8`) dispatching signal `0x11` (`SIGSTOP`) at user RIP `0x81e946667` before loading the remaining 21 `DT_NEEDED` PRXs and before `/dev/a53io` `a53io_enable_ctrlr` / `ssdd_start`.
2. Intermittent `digest_dynamic1` `EFAULT` (`0xe`) during PRX preload (`runs/syscore-boot-01` on `libSceLibcInternal.sprx`, `runs/syscore-repro-1` on `libkernel.sprx`): reproduced even with per-context AuthMgr HLE, occurring before `loadSelfBlock` is requested for `seg=8` — upstream `copyin(&pltgot[3])` / `self_pager` / `msdosfs` race.
3. `libSceGnmDriver_sys.prx` is genuinely absent from all available firmware dumps (not yet hit as a runtime blocker for `SceSysCore.elf` preload, but remains a transitive dependency for graphics libraries).

### Next debugging step
Trace PID 1's syscalls and signal delivery inside `SceSysCore.elf` immediately after `sys_regmgr_call(0x19)` returns (why PID 1 hits `ast()` with signal `0x11` at user RIP `0x81e946667` before loading its remaining 21 `DT_NEEDED` PRXs and activating `/dev/a53io` / `ssdd_start`), and isolate the upstream `copyin(&pltgot[3])` `EFAULT` race in `digest_dynamic1`. Rebuild helper recipe: copy changed `.c` into `build/prospero-qemu/src/hw/i386/prospero/` (or apply patch to `build/prospero-qemu/src/`), then `ninja -C build/prospero-qemu/out -j 4 qemu-system-x86_64.exe` with `$MSYS2_ROOT/ucrt64/bin;$MSYS2_ROOT/usr/bin` on PATH. Run test suites: `PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe python -m unittest prospero.tests.test_sbl_authmgr_ctx prospero.tests.test_titania_uart prospero.tests.test_mp4_a53io prospero.tests.test_xhci_split_control prospero.tests.test_mkdyn_init -v`.
