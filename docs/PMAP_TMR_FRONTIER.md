# Globe 7.00 pmap TMR dependency

The existing Sony QEMU capture stops before `VMMCALL` at
`FFFFFFFF80DC24DF`, with CR3 `14575000` and EFER.SVME clear. The follow-up
audit matches original ELF bytes to the saved REA evidence, checks selected
retired effects against the capture and walks the final physical tables.
No new Sony QEMU run was made. Capture audit (`evidence/pmap-tmr-frontier/audit.json`, excluded local research artifact)

## Original code and observed state

- Native pmap calls the pending-record loop at `80AA44CA`. The first
  `0x28`-byte record is at `FFFFFFFF83F7D0D8`. The loop requires status
  `+0x24=0` and state `+0x20=1`, executes MFENCE and WBINVD, then loads
  ID, start and length from `+0x08/+0x10/+0x18` at
  `807FA7C2/807FA7C7/807FA7CC`. The wrapper forwards
  EBX=1, RCX=`14550000`, RDX=`020A0000`. The static producer calls the
  registration routine at `80AA37F2` for ID 1 with an aligned end minus the
  start. The record's RAM delta is captured at the native batch endpoint.
  Individual instructions in that batch have no retirement credit.
- The same batch-end snapshot contains **two pending records**. After ID 1,
  a successful loop would also process ID 6 with start `16800000` and
  length `02010000`. At `807FA7DA/807FA7E5` the loop stores the return
  status and state 2 on success or 3 on error. Error reaches the diagnostic
  call at `807FA7FA` and the `UD2` guard at `807FA7FF`.
- `80DC24E2` begins the wrapper epilogue, and `8050B61A` tests low 32 bits
  of RAX. A nonzero status is propagated without compensation. A zero status
  leads to a 64-byte stack clear at `8050B645`, followed by stores at
  `8050B664..8050B679` for the 32-byte descriptor. At the saved stop its
  future VA `FFFFFFFF83630BE0` is writable and holds preexisting stack bytes.
- `psp_mbox_map_tmr` accepts IDs 1, 6, 9 and 10 and requires address and length
  to be 64 KiB aligned. The mailbox helper rejects bit 30, waits for bit 31
  set and bits 16–23 clear, writes the converted descriptor address at
  mailbox+4 and command `0x75` in bits 16–23 at mailbox+0. Completion is
  observed by polling for those bits to clear. The caller requires a nonzero
  AL and zero descriptor word `+0x04` at `8050B682/8050B686`. Either
  second-stage failure calls selector `0x15` with EBX set to the ID at
  `80DC24FC`, then returns 5. The original code has a separate stack-cookie
  check but this sequence has no mapping readback or permission check on the
  requested interval after completion.

## Conditional paging checks

If only the service result were provided with the saved CR3, the wrapper
epilogue and EAX branch are mapped. Both first call destinations are absent:
`FFFFFFFF80494140` on the zero path and `FFFFFFFF804B1928` on the error path.
The later mailbox address helper `FFFFFFFF808C4580` and its caller's index
globals at `FFFFFFFF84418BE4/BE8` also lack translations. These are offline
walks of captured tables, with no resulting guest fault observed.

The last verified index stores give direct-map base `FFFFAFE100000000`.
The helper's literal `FDC10570` therefore yields candidate register VA
`FFFFAFE1FDC10570`, which walks to PA `FDC10570` in the snapshot. The walk
establishes the address translation. Device backing and mailbox transactions
were outside the captured execution.

## Remaining platform contract

The ID 1 argument range is `[14550000,165F0000)`. It contains the active
page-table root and two more table pages used by the saved instruction
translation. The lab has an unowned tail `[165E2000,165F0000)`. Clearing
ordinary guest mappings cannot stand in for the effect named by the
`unmap HV PT failed` error. Values for other returned registers, the
effects of `0x14` and `0x15` on ownership and second-stage translations,
and the PSP command's authorization, completion writes and synchronization
remain unresolved.

The smallest next evidence step is a matched, read-only platform trace for
the ID 1 request bracketing the `0x14` return and `0x75` completion, with
the affected ownership and translation state and the mailbox/descriptor
preimages and postimages. The saved diagnostics identify the subsequent
page translations to verify once a supported return is available. Native
pmap `FFFFFFFF80AA3480` has not returned. The continuous baseline is 72,356
instructions and the separate checked subset excluding native batches is
72,372.
