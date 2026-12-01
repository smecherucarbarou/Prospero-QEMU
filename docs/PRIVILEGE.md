# Original two-CPU privilege probe

`guest/privilege/` contains independently authored NASM code. It reuses our
Multiboot loader and AP startup stub, not a third-party kernel or trampoline.
`ps5lab/privilege.py` compiles it, runs bounded QEMU processes and validates
physical captures against CPU exception logs and QMP state.

The PC has two actual CPUs, APIC/QMP indices 0 and 3, discovered through
checksummed ACPI. INIT/SIPI launches the AP. Both use the EPYC model without
custom CPU properties so the identical guest can run on clean upstream QEMU.

| Object | CPU 0 | CPU 3 |
| --- | --- | --- |
| Supervisor record | `61000` | `62000` |
| GDT / TSS base | `61400` / `61500` | `62400` / `62500` |
| RSP0 top | `98000` | `78000` |
| IST1 top / lower guard | `6a000` / `65000` | `6f000` / `6a000` |
| IST2 top / lower guard | `168000` / `163000` | `16d000` / `168000` |
| CR3 / user PT | `180000` / `183000` | `190000` / `193000` |
| User data physical page | `500000` | `501000` |
| User task stack tops | `512000`, `522000` | `532000`, `542000` |

Addresses in the table are hexadecimal. Shared user code is read-only at
`400000`; user data VA `500000` resolves to private physical pages. Each task
has a writable NX 4 KiB stack above an unmapped guard. Each CR3 maps only its
own CPU's user stacks. The low kernel PT at `1a0000` keeps kernel data, GDT,
TSS, stacks and page tables supervisor-only. Kernel high aliases remain
supervisor-only. CR0.WP and EFER.NXE are enabled.

Selectors are kernel CS/SS `08/10`, user CS/SS `23/1b`, TR `28`.
Each GDT has its own available TSS descriptor; LTR marks the memory descriptor
busy. RSP0 and IST fields are checked from physical RAM, independently of the
guest's reported counters. The I/O bitmap starts beyond the TSS limit.

## Transitions and scheduling

INT 80 is an interrupt gate with DPL3, no IST: the CPU selects TSS.RSP0.
The periodic LAPIC vector 40 also uses RSP0. #GP, #PF, #SS and #UD select
IST1; #DF has a separate IST2 and is never accepted as a successful test.
INT 81 has DPL0 and must reject an invocation from user mode.

STAR supplies the same user/kernel selectors for SYSCALL/SYSRET. LSTAR points
to our entry code; FMASK clears IF, DF, TF, NT and AC on entry. Before changing
GS or RSP, the entry code stores RSP, R11 and RCX through the still-active user
GS into the private user page. It then explicitly SWAPGS, saves user RSP and
loads the per-CPU kernel stack. Hardware does neither of those operations.
The return code restores RSP and explicitly SWAPGS before 64-bit SYSRET.
Normal return targets are restricted to our canonical code page.

Both entry paths save all 15 GPRs and a full five-qword return frame. The
frame is 176 bytes including vector and error slots. Each CPU runs two user
contexts with distinct stacks, task IDs and register sentinels. Periodic LAPIC
interrupts copy the outgoing frame into supervisor memory, select the other
frame and IRETQ back to CPL3. No cooperative yield causes those switches.
Users validate their CPU/task identity, preserved registers, monotonically
restored progress, syscall RCX/R11 semantics and IF/DF/CF behavior. INT returns
also preserve explicit RCX/R11 test values. Counters are separate per task and
CPU. The final timer event parks in the kernel to preserve evidence; it is
counted as a tick, but not as a completed return to the next user context.

## Deliberate exceptions

Both CPUs execute the same ordered tests in task 0. Each is accepted only
with its exact fault RIP and error code, expected CS/SS and IST1 frame address.
CR2 is checked for #PF; its previous value is recorded but ignored for #GP.

| Test | Vector / error | Additional check |
| --- | --- | --- |
| Read supervisor record | #PF / 5 | CR2 = own record |
| CLI in CPL3 | #GP / 0 | Original user RIP |
| INT 81 DPL0 | #GP / `40a` | IDT selector error |
| Noncanonical data address | #GP / 0 | Address `0000800000000000` |
| User stack guard write | #PF / 6 | CR2 = guard page |
| PUSH on read-only user stack | #PF / 7 | CR2 = top - 8; IST remains usable |
| Execute NX user data | #PF / 21 | CR2 and RIP = `500000` |
| Write other CPU's unmapped user stack | #PF / 6 | Peer virtual address |
| IRETQ to noncanonical target | #GP / 0 | CPL0 at the IRET instruction, unchanged kernel stack |
| PUSH on kernel stack guard | #PF / 2 | CPL0, old SS null, alternate IST actually selected |
| Write other CPU's kernel context | #PF / 7 | Peer marker remains unchanged |

The read-only-stack test changes one PTE through our own kernel service and
executes INVLPG. Its expected exception handler restores that PTE and resumes
at the next authored test. Nested kernel exceptions restore the original
outer frame through IRETQ. These are deliberate test recoveries in our own
code, never patches to third-party checks or firmware.

## Evidence and limits

The host pauses both CPUs coherently and saves raw records, user pages and
page tables, QMP registers, CPU exception logs, command lines and hashes.
It recomputes the verdict from those files; an exit code or `RING:PASS` string
alone is insufficient. Captured timer logs must corroborate each CPU's tick
count and CR3. Failed runs remain diagnostics, not successful execution.

Reproduce the custom build with `scripts/build-qemu-display.ps1`, the clean
comparison build with `scripts/build-qemu-upstream.sh` under MSYS2, and the
full suite with `scripts/test-phase9.ps1`. The clean build pins QEMU
`98b060da3a4f92b2a994ead5b16a87e783baf77c`, checks tracked source cleanliness
and never calls `prepare_qemu.py`.

This is a small architectural scheduling probe. It does not implement a
complete scheduler, save FPU/SIMD/XSAVE state, test signal delivery, exercise
NMI entry races, test five-level paging, or validate WHPX/KVM. The normal
EPYC SYSRET path is tested; Intel-specific noncanonical SYSRET semantics are
not inferred from AMD behavior.

Architectural sources: [AMD APM Volume 3, revision 3.36, IRET pp. 394-395 and
SYSCALL/SYSRET](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf),
[Intel SDM Volume 2B, SYSCALL/SYSRET](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-2b-manual.pdf).
AMD's IRET pseudocode checks canonical RIP before the outer-privilege return;
that differs from AMD SYSRET's documented sequence. These are standard CPU
contracts, not specifications of Sony platform software.
