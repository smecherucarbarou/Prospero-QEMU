# Bounded MP4 assist configuration retention

After native TSC execution, Sony reaches `FFFFFFFF80DCAE83`, writing zero to PA `E04F7000` through its existing writable/NX DMAP translation. Paging is already present; the region is in the PCI/MMIO hole, not usable RAM. Original strings identify the surrounding function as `mp4_set_param_for_assist_mode`. The routine is called from `80BC9C12` and obtains its base `E0400000` from the existing native `808C4530` query. The end of the routine performs these 32-bit stores:

| RIP | Physical address | Original value |
| --- | --- | --- |
| `80DCAE83` | `E04F7000` | 0 |
| `80DCAE8F` | `E04F8000` | 0 |
| `80DCAEA1` | `E04F9000` | native DWORD at `84496BB8` |
| `80DCAEA9` | `E04F6000` | `20020000` |

The authentic meaning of these words and subsequent MP4 command processing is unknown. The opt-in `--mp4-assist-mmio` profile adds only an experimental retained-word MMIO device, `ps5-mp4-assist`, at `[E04F6000,E04FA000)`. It accepts exactly four aligned 32-bit register addresses. Writes retain the supplied DWORD; reads return only a previously written word. Reset invalidates all readable words. Unknown offsets, widths and unwritten reads return transaction errors and remain rejected by guest-memory policy. There is no fabricated reset/ready/completion status, interrupt, DMA, command engine or ordinary-RAM mapping.

The existing instruction verifier authorizes only those words in this profile, checks the real native translation, and requires an actual QEMU device write trace plus MMIO readback after each native store. No initial preimage is guessed for unwritten registers. Independent replay checks trace bytes, operands, register effects, translations and postimages. Diagnostic debugger readbacks are not counted as native instructions. The device has no validated migration format, so migration is blocked when attached.

`scripts/build-sony-mp4-compat.py` reuses existing QEMU compilation/link rules and objects to build a separate executable. Stock, Titania, CPUID and TSC binaries are preserved by hash. No previous model is replaced. The unchanged 16-GiB E820 and CPU identity are freshly measured for the new binary. Reproduce with the native TSC command in `NATIVE_TSC_CONTINUATION.md`, adding `--mp4-assist-mmio` and using `runs/native-mp4-profiles`.

Execution, independent replay, exact write receipts, UART and regression results are retained under `evidence/native-mp4-continuation/`. This configuration latch is explicitly experimental and does not establish authentic MP4 emulation.

The first original-kernel capture passed independent replay with 243,972 individually verified Sony instructions, 10,352,421 separate batch events and the existing five HLE interventions. All four native MP4 writes were read back: 0, 0, `7CA0`, `20020000`. Last retired RIP `FFFFFFFF80DDFCD5`; next `FFFFFFFF80DDFCD6`, CR3 `14564000`. That next instruction reads message-buffer header magic, at VA `FFFFAFE52DBFFFC0` / PA `42DBFFFC0`. Its native translation is present; the missing dependency is ownership tracking for the buffer, not a missing page or guest exception. SYSINIT was not reached and UART was empty.

The original code already carved the buffer: store `80BCAAAD` shortens the last physical interval from `42DC00000` to `42DBE8000`; store `80BCAAD8` records DMAP pointer `FFFFAFE52DBE8000`. The requested size at `841C2BF0` is `18000` (96 KiB), already 16-KiB aligned. The `--native-msgbuf-owner` extension admits exactly that retired carve into the existing memory manager, validates E820 backing and disjointness from the application allocation and all existing reservations, walks every page writable/NX under native CR3, and captures the actual physical preimage. It compares the live virtual header with that preimage. It creates no allocation or mapping, supplies no initialized state, and lets Sony evaluate/reset its own header. Replay reconstructs ownership at the original store, checks the snapshot and raw RSP header read, and verifies subsequent native writes. The existing bounded REP snapshot path now uses active native tables after CR3 changes and retains page-by-page physical checks, full preimage/postimage comparisons and register/flag checks. Entry-time REP behavior remains unchanged.
