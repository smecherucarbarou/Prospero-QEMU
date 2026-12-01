# Phase 6 — registru de dependențe și compatibilitate

Comparația folosește obiectele Git nemodificate ale referinței
[`R0nov4/ps5-kernel-qemu`, `429fe62d1f611f09a925354ab17f5ef65e1786bd`](https://github.com/R0nov4/ps5-kernel-qemu/tree/429fe62d1f611f09a925354ab17f5ef65e1786bd),
în special `run.sh`, `wp3_boot/trampoline.asm`, `wp3_boot/patches.inc`,
`scripts/wp21_patch_g18_socpci.py`, `scripts/wp21_patch_g28_apicvector.py`
și rapoartele MSR/SYSINIT deja auditate. Worktree-ul local independent,
imaginile și logurile sale nu sunt resetate sau executate de Phase 6.
Auditul anterior numără 676 înregistrări trampoline și 7.621 fragmente de diff;
acestea nu reprezintă tot atâtea cerințe hardware independente.

Clasificările se aplică exact rândului respectiv: **Implemented and verified**,
**Partially implemented**, **Understood but unimplemented**, **Unknown**,
**Blocked by missing authorization or technical evidence**.

| Categorie / cerință | Clasificare | Dovadă sau dependență lipsă |
| --- | --- | --- |
| CPU x86-64 standard pentru Linux | Implemented and verified | QEMU TCG EPYC, două vCPU, paging/PAE/LMA observate prin QMP, procese reale; avertismentele TCG CPUID sunt păstrate |
| CPU/MSR specifice PS5 și hypercalls | Partially implemented | Probele anterioare verifică TSC MSR coerent și #GP opțional; nu validează CPUID Zen 2 exact, MSR debug/power, VMMCALL sau privilegii originale |
| Virtual-memory Linux și allocator funcțional | Implemented and verified | Linux construiește tabelele și alocă root/procese; mapări, CR3, meminfo și execuție user-space, fără injecție de stare live |
| Layout VM PS5 și rezervări/coerență SoC | Partially implemented | Aliasele KVA/DMAP sintetice sunt testate anterior; RAM fizic, rezervări, IOMMU și inițializarea originală nu sunt stabilite |
| Contract SeaBIOS → ISOLINUX → Linux | Implemented and verified | ISO original, comandă serială exactă, initramfs, init/OpenRC și boot repetat; ABI-ul sintetic nu este utilizat |
| Contractul reconstruit al referinței | Understood but unimplemented | Copie la PA 0x1e3f0000, parametri 0x9b000, metadata 0x22224000, GS/per-CPU și entry 0xffffffff9e642a90 sunt documentate; nu sunt un contract cold boot Sony validat |
| Timere/întreruperi/SMP PC | Implemented and verified | Linux ACPI APIC/FACP, două CPU online, LOC crescător pe ambele, sched_switch pe ambele; IOAPIC GSI10/ACK/EOI rămâne verificat de regresii |
| Topologie IRQ/AP-start și calibrare PS5 | Unknown | Referința G28 elimină ramura de panică la alocare vector și lasă IRQ neconectat; un mesaj SYSINIT nu verifică întreruperea sau schedulerul |
| PCI/MMIO standard și UART PC | Implemented and verified | Enumerare PCI și VirtIO, IDE CD boot, serial 16550 TX/RX pentru login/script/arhivă; nu este protocol Titania complet |
| PCI SoC PS5 și Titania completă | Partially implemented | TX Titania sintetic este păstrat; RX/FIFO/IRQ/timing necunoscute. G18 referă ID-urile 1022:13df/13e4, dar înlocuiește absența bridge-ului cu ENOMEM, fără model de dispozitiv |
| Scheduler/threaduri Linux | Implemented and verified | Threaduri Kthread=1 cu runtime/timeslice crescător și trace; patru procese preemptate, context-switch deltas, execuție pe ambele CPU |
| Scheduler/threaduri Sony și SceSwapper | Blocked by missing authorization or technical evidence | Stare cold-entry/per-CPU și subsisteme originale nevalidate; milestone-ul extern se termină în nonsleeping-lock, nu dovedește execuție userland |
| Storage/filesystem standard | Implemented and verified | VirtIO block, tmpfs live, FAT32 data disk, nonce și 1 MiB, contoare QMP/proc, readback host independent și aceeași imagine citită la al doilea boot |
| Root persistent instalat de pe disc | Understood but unimplemented | Următorul test separat; ISO-ul actual inițializează root în RAM și montează doar datele de pe disc |
| Storage/FS/system services PS5 | Unknown | Controller, reset, DMA/IOMMU, erori, layout și servicii originale lipsesc; VirtIO/FAT32 nu sunt înlocuitori de protocol Sony |
| Secure processor, PSP/ICC/CCP/mailboxes | Blocked by missing authorization or technical evidence | Nu există contract validat pentru comenzi, stări, reset/IRQ, ownership sau intrări autorizate; nu se fabrică ready/done sau return-zero |
| Graphics standard | Implemented and verified | Cele trei cazuri framebuffer anterioare și transfer/readback Vulkan sunt păstrate; prezentarea vizibilă SDL rămâne dovada istorică Phase 5 |
| Graphics PS5 | Unknown | GPU MMU/rezidență, doorbells/cozi, pachete/tiling/descriptor, shader ISA/metadate și sincronizare originale nu sunt implementate |
| Input Xbox One S | Partially implemented | Backend/mapări/ABI și diagnostice offline păstrate. Captura fizică anterioară nu a primit evenimente; Phase 6 nu face polling fizic nou |
| Input guest PS5/DualSense | Understood but unimplemented | Nu există bridge HID/protocol guest original; compatibilitatea controllerului nu blochează Linux |

Rezultatul extern raportat de utilizator — `SIE CONFIDENTIAL`, Build ID
`99dd70d51abadddd`, `Device configuration finished.` și
`sx_slock(allproc): SceSwapper has nonsleeping lock` — rămâne al mediului
experimental R0nov4, cu kernel modificat și stare reconstruită. Phase 6 nu îl
reproduce și nu îl atribuie QEMU-ului nostru. Numărul de patchuri eliminate
prin acest experiment Linux este **zero verificat**. Nu sunt executate imagini
proprietare sau implementate bypassuri de criptare/DRM/secure boot.
