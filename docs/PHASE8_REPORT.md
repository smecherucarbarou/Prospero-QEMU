# Phase 8 — execuție multicore și corecție TSC/INIT

Raport din 13 noiembrie 2026. **Ambele CPU pornesc și execută corect proba
arhitecturală independentă**, cu INIT/SIPI, stive separate, FS/GS/KernelGS
distincte și IPI request/reply cu EOI. Aceste capabilități funcționau deja în
QEMU upstream. **Defectul nou confirmat și corectat** este pierderea offsetului
TSC din extensia noastră la INIT. Nu este demonstrată compatibilitate Sony nouă.

## 1. Git, surse și executabile

Bază: `20ca6cd73e95075268de5e85db71bdd328021f2e`, pe
`experimental/phase3-boot`. `main` rămâne la
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.
Noul commit este indicat în răspunsul final și se poate identifica prin
`git log -1 --format=%H -- docs/PHASE8_REPORT.md`. Nu se face push.

QEMU v11.0.0 provine din
`98b060da3a4f92b2a994ead5b16a87e783baf77c`, plus overlay-urile existente și
`0003-tcg-preserve-tsc-on-init.patch`. Buildul a recompilat
`target/i386/helper.c` și a linkat executabilul SDL/pixman.

| Executabil | SHA-256 |
| --- | --- |
| Phase 7 păstrat local | `7762dd45725e7c17e49ad38bb64cd9db2a4db3f0754a1024176e9e6f4976bf09` |
| Phase 8 corectat | `ca2f6a2a4e634c0b56d0df099f57a0218e064de719dc5aa5eea48ab83d634a68` |

Copia anterioară este în `build/phase8-baseline`; executabilul headless existent
este păstrat separat și verificat prin hash. Sursele/testele și toate dovezile
anterioare sunt păstrate. Manifestul fixează conținutul surselor testate înainte
de commit; nu pretinde că testele au rulat pe un commit încă necreat.

## 2. Inițializarea ambelor vCPU

Guestul `guest/smp/` este scris independent și construit cu NASM. Refolosește
loaderul propriu neschimbat, nu un trampoline Sony. BSP descoperă CPU enabled
din RSDP/RSDT/MADT cu checksum. Cazul principal are patru sloturi posibile, dar
**două CPU efective, cu APIC ID/index QMP 0 și 3**. Intrările disabled sunt
ignorate. Al doilea caz verifică ID-urile 0/1 sub TCG single-thread.

AP trece efectiv real mode→protected mode→long mode, cu CR3/PAE/LME/PG,
stivă proprie și entry publicat de BSP. QMP confirmă paging și bazele FS/GS
pentru ambele CPU, separat de mesajele guestului. Sunt verificate RSP-urile
inițiale `0x98000`/`0x78000`, intervalele stivelor ISR și canarii inferiori.

## 3. INIT/SIPI și confirmarea de startup

BSP trimite INIT assert/deassert și două SIPI vector 0x10, cu întârzieri HPET
de 10 ms și 200 us. Confirmarea este publicată în memorie numai după setup-ul
AP. Numărul de entry-uri trebuie să fie unu pentru primul startup, respectiv
doi după re-INIT/SIPI. Al doilea SIPI nu produce un entry suplimentar în AP activ.
Controlul fără SIPI expiră în guest cu eroare explicită, nu cu timeout host.

Hostul nu setează RIP/MSR/CR3 și nu produce INIT/SIPI în locul guestului.
El doar oprește/citește checkpointuri, scrie ACK-uri de captură și cere resetul
complet documentat. Protocolul și harta memoriei sunt în [SMP.md](SMP.md).

## 4. Izolarea per-CPU și contextul

Fiecare CPU are o pagină de record/sentinele și baze FS, GS, KernelGS distincte.
Ambele execută trei scrieri necanonice și primesc #GP(0), fără schimbarea bazelor.
Diagnosticele MSR identifică explicit CPU 0 și CPU 3 și concordă cu mailbox-ul.

BSP modifică propria bază GS și datele asociate între runde; AP își păstrează
propriile baze și valori. În ISR, SWAPGS selectează markerul KernelGS al CPU-ului
curent și apoi restabilește bazele. Sunt verificate și FS, R12/R13 și stivele.
Controlul cu GS AP către stocarea BSP detectează aliasul și eșuează explicit.

**Proba standalone rămâne la CPL0.** Nu este un scheduler sau un OS complet,
nu demonstrează tranziția CPL3→CPL0 prin TSS/IST și nici salvarea contextului
FPU/SIMD de proces. Contextul per-CPU este verificat la checkpointul core,
înainte de reinițializarea AP pentru TSC. Câmpurile de bază rămase în record
după acel INIT sunt observațiile checkpointului, nu afirmații despre MSR-urile
actuale ale AP-ului repornit pe traseul minimal de citire TSC.

## 5. IPI, vectori, EOI și ordering

Patru runde per boot: **0x51 BSP→AP**, apoi **0x52 AP→BSP**. Sunt cerute rolul
corect, secvență monotonă, bit ISR setat în handler, EOI și bit ISR curățat
înaintea ACK-ului. TPR-urile independente sunt 0 și 0x10.

Mailbox-ul se coroborează cu trace-ul APIC și QEMU interrupt trace: destinațiile
și vectorii trebuie să alterneze exact. Cazul principal repetă secvența după
resetul complet: **8 request-uri + 8 reply-uri** pe două booturi. Cazul
single-thread are 4+4. Acestea sunt runde de verificare, nu teste independente
adăugate artificial la numărul de regresii.

## 6. Controale negative

| Control | Dovadă observată | Rezultat |
| --- | --- | --- |
| Fără SIPI | AP starts/online=0; lipsește livrarea SIPI vector 0x10 | Error 1 `ap-startup`, exit 35 |
| Request către BSP | Un INT 0x51 pe rolul greșit; fără reply 0x52 | Error 3 `ipi-target`, exit 35 |
| GS AP partajat cu BSP | Ambele baze GS devin `0x61308`, dar sentinelele proprietarilor diferă | Error 2 `per-cpu-isolation`, exit 35 |
| EOI omis | ISR AP păstrează bitul `0x20000`, EOI count=0, fără reply | Error 4 `missing-eoi`, exit 35 |

Sunt păstrate adresele exacte ale etichetelor de diagnostic și registrele CPU.
Un control trecut înseamnă eșecul așteptat detectat, nu succes al comportamentului
defect. Aliasul GS este injectat în codul nostru pentru a valida detectorul;
nu este prezentat drept o scurgere reală descoperită în QEMU.

## 7. Defecte descoperite și corecții

**Defectul QEMU custom:** `ps5lab_tsc_offset` era în zona curățată la reset,
în afara regiunii restaurate de `do_cpu_init`. Astfel, setup-ul inițial SMP și
IPI treceau, dar o reinițializare AP pierdea efectul WRMSR TSC anterior.

Proba A/B folosește exact aceiași octeți loader/kernel, verificați prin SHA-256:

- Executabil vechi: AP TSC `0x1234567800000335` înainte de INIT, apoi
  `0x000000001179e3d8`; core SMP trecut, urmat de error 8 `tsc-lost-on-init`.
- Executabil corectat, observația finală: `0x1234567800000501` înainte,
  `0x1234567803e58ffb` după INIT/SIPI; RDMSR citește ulterior
  `0x1234567803e671f7`. Tagul și progresul sunt păstrate; tagul distinct al BSP
  rămâne neafectat.

[AMD Vol. 3, RDTSC](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf)
specifică faptul că INIT nu modifică TSC. Patchul restaurează numai offsetul
nostru pe calea INIT. Resetul complet continuă să-l elimine: după QMP reset,
valorile inițiale observate sunt `0x31c458df`/`0x33a500df`, fără tagurile
artificiale, iar testul întreg se repetă. Aceasta nu este o măsurătoare a
frecvenței PS5 sau a resetului exact la zero al contorului QEMU de bază.

**Corecții de implementare/harness**, păstrate separat în diagnostice:
DEFAULT ABS explicit și adresare MMIO prin registre pentru NASM; simbolul
`CPU_LOG_RESET` corect; selectarea indexului CPU real 3, în loc de presupusul 1;
omiterea `-no-reboot` în proba care cere QMP reset. Prima încercare cu
`-no-reboot` a închis emulatorul la cererea de reset și este arhivată ca eșec
de harness, fără a fi contabilizată drept validare de reset.

## 8. Regresia Alpine și rezultatele exacte

Baseline înainte de modificări: **75 teste Python/qtest**, toate suitele
existente, inclusiv cele trei scenarii Alpine. După implementare:

- **77 teste Python/qtest**, fără skip: 75 păstrate + două teste de contract
  pentru mailbox și respingerea probelor corupte/aliased/reordered;
- **6 scenarii SMP**, două pozitive și patru controale negative;
- proba A/B pe executabilul păstrat izolează defectul TSC după core SMP reușit;
- **12 scenarii sintetice**, plus repetarea aceleiași amprente de fault;
- **4 scenarii MSR** existente;
- **3 scenarii Alpine 3.24.4 / Linux 6.18.60-0-virt** trecute, cu scheduling,
  execuție pe ambele CPU, procese user-space și shutdown normal prin QMP.

Deltele context-switch Alpine sunt **9.476 / 8.930 / 8.445**, cu întreruperi LOC
pe ambele vCPU în fiecare caz. Discul VirtIO/FAT32 păstrează 1 MiB după shutdown
și repornire, confirmat și prin citirea FAT independentă de host. Hashul datelor:
`8d28dcfbffb446bfc606e7e7ec296c72a6f07808400b1361a25eb6756ae5fcb2`.
Al treilea scenariu este un boot Linux cu control storage fără disc, nu un al
treilea succes storage. Nu s-a observat coruperea stării CPU verificate;
aceasta nu constituie validarea tuturor registrelor/extensiilor posibile.

## 9. Graphics, GPU și controller

Cele **3 cazuri grafice** trec: framebuffer 640×480 padded, 800×600 și controlul
fără display. Vulkan trece **171 backend / 27 bridge / 22 queue / 22 texture**
verificări, plus proba originală pe RTX 5060 Ti. Nu sunt schimbări GPU/cosmetice.
Scanoutul și transfer/readback sunt verificate automat; fereastra SDL nu a fost
observată fizic din nou, iar dovada vizuală rămâne cea din Phase 5.

XInput și testele offline sunt păstrate. Diagnosticul a rămas pasiv, fără polling
nou sau reconectare cerută pentru Xbox One S. Captura fizică anterioară nu
confirmă evenimente primite; inputul fizic și bridge-ul guest rămân nevalidate.

## 10. Implicații exacte pentru compatibilitatea PS5

| Origine | Ce putem afirma |
| --- | --- |
| Upstream QEMU | INIT/SIPI, long mode pe AP, stive/context CPU separate, LAPIC fixed IPIs și EOI existau și funcționau înainte de patchul nostru |
| Cod propriu de test | Descoperire/handshake, sentinele per-CPU, controale negative și corelare mailbox/QMP/trace reproducibile |
| Modificare QEMU proprie | Pierderea offsetului TSC la INIT a fost confirmată pe executabilul vechi și corectată |
| Sony-specific | Nicio compatibilitate nouă demonstrată independent; nu se atribuie acest rezultat mediului R0nov4 |
| Dovezi insuficiente | Nu sunt cunoscute contractul Sony AP-start/hypervisor, starea kernel per-CPU, topology/IRQ/MMIO și serviciile platformei originale |

Matricea existentă a fost actualizată în
[PHASE7_COMPATIBILITY.md](PHASE7_COMPATIBILITY.md). Milestone-ul extern
SceSwapper rămâne al mediului de referință modificat, nu un rezultat al Phase 8.
Nu a fost relansată nicio imagine proprietară sau retras verificat vreun patch
original. Nu s-au eliminat protecții ori checks de securitate.

## 11. Blocaje și păstrarea dovezilor

Rămân necunoscute/neimplementate contractul cold-entry Sony, memoria/per-CPU
originale, CPUID/MSR/debug/hypercalls specifice, SoC PCI/MMIO/IRQ, PSP/ICC/CCP,
storage/filesystems/servicii și GPU/input originale. Testele actuale nu acoperă
CPL3/TSS/IST în guestul SMP, nesting de întreruperi/priorități complexe,
shootdown TLB, migrare, WHPX/KVM sau sincronizare/frecvență TSC hardware.

Manifestul Phase 8 (`evidence/phase8/manifest.json`, excluded local research artifact) păstrează hashuri de surse,
executabile/firmware, configurații, build NASM/GCC, timestampuri și rezultate.
Sunt incluse snapshoturi core/finale, canari, CPU/APIC traces, QMP/qtest,
diagnostice de eșec și probele OS/native. Imaginile și executabilele nu sunt
comise. Reproducerea exactă este în [SMP.md](SMP.md).

## 12. Următorul milestone justificat

Tranziție autentică **CPL3→CPL0→CPL3** prin interrupt gate/IRETQ pe ambele CPU,
cu TSS/IST și stivă kernel distincte, FS/GS păstrate și faulturi de privilegiu/
stivă controlate. Aceasta extinde limita actuală CPL0 și este o dependență
arhitecturală reală pentru contexte kernel/user, fără a cere software Sony.
