# Phase 7 — matricea de compatibilitate

**Actualizare Phase 10:** launcherul fix activa anterior politica legacy și
omitea corecțiile TSC/MSR deja existente. Corecția este verificată cu aceiași
octeți proprii, inclusiv prin CLI efective. Handoff-ul și prima instrucțiune
sunt observate hardware; MSR 0x1dd rămâne #GP, iar DMAP 1 GiB exclude UART-ul.
Acestea sunt integrare/configurație standard, nu implementări Sony noi.
Referința este auditată read-only; nu s-a executat o imagine proprietară.
Detalii în [PHASE10_REPORT.md](PHASE10_REPORT.md).

**Actualizare Phase 9:** CPL3→CPL0→CPL3, GDT/TSS/RSP0/IST per-CPU,
SYSCALL/SYSRET și INT/IRETQ, protecția paginilor user și preempția a patru
contexte sunt verificate prin guest original. Overlay 0004 corectează validarea
RIP necanonic la IRETQ, defect reprodus și în upstream curat. Detaliile și
limitele sunt în [PHASE9_REPORT.md](PHASE9_REPORT.md). Nu reprezintă execuție
de kernel Sony sau verificarea unui scheduler complet.

**Actualizare Phase 8:** proba SMP verifică acum INIT/SIPI, stive distincte,
baze per-CPU și IPI directed cu EOI. Acestea funcționau deja în QEMU upstream.
Corecția proprie nouă privește exclusiv păstrarea offsetului TSC la INIT.
Raportul și limitele CPL0 sunt în [PHASE8_REPORT.md](PHASE8_REPORT.md).

Bază: `0e800f27785e969aefff225a711d10abdb3c287a`, continuată pe
`experimental/phase3-boot`. Analiza inițială folosește sursele și dovezile
Phase 3–6; coloanele de implementare includ apoi corecția Phase 7 verificată.
Nicio proprietate standard PC nu este atribuită automat hardware-ului PS5.

Clasificări: **V = Verified working in our emulator** (cu scopul precizat),
**R = Verified only in the reference environment** (doar observația precizată),
**P = Partially implemented**, **U = Understood but not implemented**,
**? = Unknown or unsupported by public evidence**,
**A = Blocked by authorization requirements** (experimentul de execuție, nu
cercetarea publică a protocolului). O clasificare V pentru Linux sau o probă
sintetică nu este V pentru Sony.

Surse și convenții:

- **Q**: QEMU v11.0.0, `98b060da3a4f92b2a994ead5b16a87e783baf77c`, plus
  overlay-urile versionate în proiect; sursele locale `target/i386`, `hw/i386`,
  `hw/intc`, `hw/timer`, `hw/block/virtio-blk.c` și documentația PC a acelei revizii.
- **R0**: obiectele Git fixate ale
  [R0nov4, `429fe62d1f611f09a925354ab17f5ef65e1786bd`](https://github.com/R0nov4/ps5-kernel-qemu/tree/429fe62d1f611f09a925354ab17f5ef65e1786bd).
  `run.sh`, `wp3_boot/trampoline.asm`, `patches.inc` și rapoartele sale sunt
  ipoteze de cercetare. Worktree-ul local modificat și `serial.log` sunt intrări
  separate, hash-bound; nu se presupune că launch-ul lor are hashul QEMU-ului nostru.
- **AMD**: [Family 17h OSRR 56255, rev. 3.03](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf),
  pp. 25 și 120–121: lățime VA, FS_BASE, GS_BASE, KernelGSbase. Documentează
  arhitectură CPU; nu este specificația SoC sau firmware PS5.
- **P6/P7**: rulări proprii, hashuri și artefacte în `evidence/phase6` și
  `evidence/phase7`; **H**: loguri/metadate istorice în `runs/`, din cercetarea
  ulterior amânată Phase 4, inspectate acum fără relansare.

| Cerință | Clasă | Sursa dovezii și comportament implementat | Comportament lipsă / limită | Următorul test verificabil |
| --- | --- | --- | --- | --- |
| CPU identification/CPUID PC | V | Q `cpu.c`, P6/P7 cpuinfo și QMP; EPYC și EPYC-Rome execută probele; TCG filtrează facilitățile neimplementate | Nu este identitate Zen 2 Sony; avertismentele sunt păstrate | Captură structurată a frunzelor CPUID pentru toate vCPU, comparată cu feature bitmap acceptat |
| CPUID PS5 exact | ? | R0 folosește EPYC; descrierea comercială Zen 2 nu definește toate frunzele | Stepping, leaves, topologie și facilități Sony nevalidate | Comparație doar cu o captură CPU autorizată și identificată |
| MSR standard TSC | P | Overlay 0001 și regresiile; Phase 8/0003 păstrează offsetul arhitectural al AP la INIT, iar resetul complet elimină offsetul | Frecvență, skew/sincronizare SMP, resetul exact la zero al contorului de bază, migrare și SVM nesting nevalidate | Probă TSC cross-vCPU cu barrier și bound, fără a deduce frecvența PS5 |
| MSR standard FS/GS/KernelGS | V | P7 #GP pentru baze necanonice; P8 izolare; P9 FS user, GS user/per-CPU kernel și SWAPGS explicit la CPL3 entry/return | Nu este structura per-CPU Sony; NMI entry races nevalidate | NMI pe ferestrele de SWAPGS, cu IST separat |
| Canonicalitate 48/57 biți | V | Q `cpu_x86_virtual_addr_width`; trei profiluri P7, CPUID 80000008 verificat; limitele ambelor jumătăți VA | Profilul EPYC+LA57 este experimental și nu reprezintă PS5; paging cu cinci niveluri nu este testat | Proba cu tabele reale de cinci niveluri, independentă de validarea MSR |
| MSR debug/platform 0x1dd și altele | ? | R0 rapoarte MSR; H arată #GP la RIP ffffffff9ebe1975, RCX 1dd; fallback strict existent | LBR/last-exception, enable, reset și semantica modelului nu sunt implementate complet | Test de instrucțiuni propriu cu specificație AMD a modelului; fără read-zero fictiv |
| Long-mode initialization | V | Loaderul propriu PAE/LME/PG și Linux; QMP CR0/CR3/CR4/EFER, două CPU | Nu reproduce toate condițiile cold-entry originale | Test reset→long mode pe AP, cu IDT/TSS și fault așteptat |
| Physical memory standard PC | V | Q harta fizică, SeaBIOS E820/ACPI, meminfo Linux și I/O standard | RAM 512/768 MiB nu înseamnă 16 GiB GDDR6 ori rezervările Sony | Guest care compară E820 cu harta QMP și probează găurile controlat |
| Physical memory PS5 și IOMMU | ? | R0 micșorează profile și reconstruiește stare din captură live | Regiuni, rezervări, ownership și DMA/coerență SoC lipsesc | Hartă autorizată cu regiuni RAM/MMIO/rezervate și teste de acces |
| VM 4 KiB, NX și INVLPG | V | Probele Phase 4 și regresiile P7: alias, remap, invalidare și fault NX | Nu este pmap Sony, page-size/kernel policy sau MMU GPU original | Probe de page-size/PAT alias și shootdown inter-vCPU |
| Kernel aliases și DMAP de laborator | V | Probele KVA/DMAP: PA 1e3f0000, KVA ffffffff9e3f0000, DMAP ffff8e7700000000; control 1 GiB/4 GiB | Constantele R0 nu garantează lifecycle original; maparea nu alocă RAM | Readback de PTE și boundary faults înainte/după remap SMP |
| DMAP/heap original și stare live | P | R0 trampoline/preload; H doar entry scurt; golul inițial DMAP pentru Titania este documentat | Pointerii live nu sunt recuperați prin simpla creștere a RAM | Contract cold-entry documentat și intrări autorizate, fără stubs |
| LAPIC/IOAPIC standard | V | GSI10 mask/pending/ACK/EOI; Linux LOC; P8 schimbă 4 request/reply IPI directed 0x51/0x52 cu ISR, EOI și ordering pe două CPU | Nu verifică vector allocator sau rutele Sony; broadcast/priorități complexe nevalidate | Priorități/nesting și reset de IOAPIC cu fault controls |
| Topologie IRQ PS5 | ? | R0 G28 NOP-ează panic branch la vector allocation; IRQ rămâne neconectat | IRQ/MSI, bridge-uri și traseele SoC sunt necunoscute | Specificație/traseu autorizat cu sursă, vector, trigger și EOI |
| Timere standard și scheduling Linux | V | HPET/LAPIC sintetice, delte LOC Linux, TSC clocksource și procese preemptate | Nu este calibrare sau performanță PS5 | Comparare virtual-time HPET/LAPIC/PIT cu bound, inclusiv reset |
| Calibrare în referință | R | `serial.log` local conține explicit `lapic: calib failed` și `invalid tsc freq` | Este verificată existența erorilor, nu funcționarea calibrării | Comparatorul trebuie să le păstreze ca diagnostice și să nu promoveze mesajul Timecounter |
| SMP și per-CPU standard | V | P8 ACPI/INIT/SIPI/IPI/EOI; P9 CR3, TSS, RSP0, IST și contexte user distincte pe APIC 0/3 | Nu este topologie Sony; cele două taskuri de pe același CPU împart CR3 | Shootdown TLB inter-vCPU cu ACK și schimbarea mapării |
| CPL3 și syscall standard | V | P9 INT DPL3/RSP0, SYSCALL cu SWAPGS și RSP explicit, SYSRET și IRETQ; CS/SS, registre, IF/DF/CF și FMASK verificate | Doar EPYC/TCG și convenția proprie; nu ABI Sony, signals sau CET | Validare a contextului FPU/SIMD și a semnalelor într-un OS deschis |
| TSS/IST și protecție user | V | P9: 11 excepții deliberate per CPU, #PF/#GP cu RIP/CPL/error/CR2, IST efectiv, guard și marker kernel peer protejat; corecție IRETQ înainte de schimbarea CPL | Prioritatea tuturor combinațiilor de erori, NMI, LA57 paging și Intel SYSRET nevalidate | Cadre return invalide combinate și test separat pe model Intel |
| Context switch sintetic | V | P9: două contexte user per CPU, stive și sentinele distincte, timer LAPIC, cadre complete GPR/IRET, progres verificat | Nu scheduler complet sau izolare între procese; FPU/SIMD/XSAVE nesalvate | Preempție cu FPU/SIMD și spații de adrese per task |
| Stare per-CPU/kernel Sony | P | R0 pregătește scratch/per-CPU; H entry și efect în memorie, fără boot complet | PCPU/thread/proc original, AP-start și lock state incomplete | Validare separată a contractului; nu confunda enumerarea SMP cu schedulerul |
| Bootloader PC/Linux | V | SeaBIOS→ISOLINUX→kernel/initramfs→init/OpenRC→login, ISO nemodificat | Nu este bootloader Sony | Boot de pe un disc nou, cu root persistent și serviciu non-root |
| Handoff reconstruit R0 | U | Trampoline: relocare 65.224.704 octeți, parametri 9b000, metadata 22224000, btext ffffffff9e642a90 | Este documentat ca sursă, nu implementat drept contract Sony validat în fluxul activ | Validare structurală a preload/per-CPU/memory descriptors înainte de orice execuție autorizată |
| Hypervisor-facing interfaces | ? | R0 VMMCALL substitutions și servicii memory/IOMMU/TMR; fallback neinventat | Argumente, efecte, erori și ownership originale necunoscute | Probe ale unei interfețe public documentate; unknown rămâne unsupported |
| UART 16550 PC | V | Login, încărcare script și export arhivă Linux prin serial bidirecțional | Nu este Titania și nu probează console locks Sony | Backpressure/EOF/reconnect controlat cu nonce și checksum |
| Titania UART TX | P | QOM propriu și DMAP MMIO, busy/data, retry și reset verificate sintetic; R0 console-chain | RX/FIFO/IRQ/baud/tty/lock path originale lipsesc; niciun patch original retras verificat | A/B numai cu autorizare și captură MMIO legitimă; separat probe de backend reset |
| PCI/MMIO PC | V | SeaBIOS alocă BAR, guest enumeră framebuffer/VirtIO; Linux descoperă ACPI/PCI | IDs PC nu sunt topologia consolei | Validare BAR size/type/conflict și MSI fără a falsifica ID-uri Sony |
| PCI SoC original | ? | R0 G18 referă 1022:13df/13e4 și substituie absența cu ENOMEM | Config space, BAR, reset, IRQ și side effects lipsesc | Protocol complet și tranzacții autorizate, apoi model strict |
| Storage/filesystem Linux | V | VirtIO, FAT32 data disk 64 MiB, 1 MiB + nonce, fsync, host FAT reader, repornire | Root este tmpfs live; nu root instalat pe disc sau storage Sony | Root persistent de pe un disc separat, apoi reset/error injection |
| Reset/eroare block-device | U | Q VirtIO are mecanisme documentate; harnessul actual testează doar absența discului | Nu sunt validate device reset, failed requests sau remount după eroare | Injectare EIO pe un disc scratch și verificarea erorilor guest/QMP |
| Storage și filesystem PS5 | ? | R0 înregistrează module și raportează erori; numele exfat/pfs nu probează un mount | Controller/DMA, layout, servicii, FS root originale necunoscute | Specificații autorizate; niciun fs/module print nu este promovat la mount |
| Kernel threading/scheduling Linux | V | Kthread=1 cu runtime/timeslice crescător și trace; patru procese preemptate | Nu demonstrează allocator/thread/locks Sony | SMP CPU affinity/idle/wakeup și întreruperi cu scheduler trace |
| Thread creation Sony în referință | R | Log local: `kthread_add ... error 12`, `kproc_create fail`, bufdaemon failures | Este verificat eșecul raportat; scheduler/userland Sony nu sunt demonstrate | Comparatorul păstrează eșecurile, iar o viitoare probă trebuie să observe context switches reale |
| System-process prerequisites Sony | ? | R0 frontier SceSwapper nonsleeping-lock; H nu ajunge la servicii | proc0/thread0/allproc, allocator, VFS, credentials, services și lock invariants nevalidate | Contract de inițializare și procese observabile, fără a elimina lock checks |
| PSP/secure processor/mailbox ICC/CCP | ? | R0 forțează anumite ready/done și raportează SysMail/service failures | Semantici autentice, stări, comenzi, reset, IRQ și intrări valide lipsesc | Cercetare publică/autorizație pentru capturi, fără bypass sau secrete |
| Execuție nouă de imagini Sony | A | Phase 7 autorizează programe proprii/open-source și comparația logurilor existente | Nu există în fluxul curent o bază de autorizare pentru relansarea imaginilor proprietare locale | Rămâne oprită; continuă testele arhitecturale și analiza read-only |
| Banner/build ID 13.60 | R | Logul local separat conține SIE/build ID 99dd70d51abadddd și device-configuration frontier | Text observat, cu provenance QEMU/hash launch incomplet; nu este boot în mașina actuală | Păstrare hash/log și origine, fără promovare la OS boot |
| Entry istoric în QEMU experimental | P | H: 9 pași debugger, bytes-match declarat, efect BDA 0000→3412; apoi #GP 1dd | Dovadă arhivată limitată; nu banner/SYSINIT/OS boot și nu execuție Phase 7 | Comparatorul o etichetează istoric și nu o relansează |
| Graphics PC și backend Vulkan | V | PCI framebuffer, QMP scanout, upload/readback pe RTX; 171/27/22/22 checks | SDL vizibil are dovada Phase 5; Phase 7 verifică scanout automat, nu fereastra fizică | Numai transport/residency cu un contract documentat și probe de sincronizare |
| GPU/display PS5 | ? | Documentația AMD publică nu specifică toate extensiile Sony; backendul nu decodează comenzi originale | GPU VA, packets/doorbells, descriptors/tiling, shadere, cache/fences/presentation originale lipsesc | Decoder bazat pe pachete autorizate și lifetime/range tests înainte de execuție |
| XInput Xbox One S | P | DLL/mapare/evenimente offline și diagnostice pasive păstrate | Captura fizică anterioară nu are evenimente; nu este HID guest PS5 | Test fizic numai după o funcție concretă care îl necesită; nu blochează boot |
| Input guest original | U | Maparea intențiilor butoanelor este documentată | Nu există encoder/descriptor/transport DualSense și funcții speciale | Un transport guest standard documentat, validat independent de modelul consolei |
| Diagnostică CPU/fault | V | P7 corelează MSR/index/value/RIP/CPU/VA width, mailbox și șase cadre #GP(0) pe profil | Nu decodifică un MSR/platform register necunoscut după asemănarea codului | Adăugarea controlată a altor reguli AMD documentate, cu control negativ |
| WHPX/KVM | U | TCG este traseul verificat; acceleratorul disponibil nu înseamnă compatibilitate | Nu există rezultat WHPX/KVM pentru aceste probe/kernel | A/B aceleași probe și aceleași limite, separat de TCG |

R0 utilizează modificări masive de kernel și reconstrucție de stare, nu un model
PS5 SoC complet. Cele 676 înregistrări trampoline și 7.621 fragmente de diff
auditate anterior nu sunt tot atâtea cerințe independente. Schimbarea Phase 7
nu retrage niciun patch original verificat. Cea mai clară lacună este contractul
de inițializare și serviciile/platforma originale, nu absența unui logo grafic.
