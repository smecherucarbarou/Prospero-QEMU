# SMP — reproducere, ABI și semnificația dovezilor

Din `<repo>`, pe `experimental/phase3-boot`:

```powershell
.\scripts\build-qemu-display.ps1 -Jobs 2
.\scripts\test-phase8.ps1 *> build\phase8-all.log
# Doar cele șase scenarii SMP:
python scripts/test-smp.py --qemu build/qemu-display/qemu-system-x86_64.exe
# Reproducerea defectului pe executabilul păstrat Phase 7:
python scripts/test-smp.py --baseline --one --qemu build/phase8-baseline/qemu-system-x86_64.exe
```

Sunt folosite NASM, Python standard și QEMU construit din sursa fixată.
`scripts/prepare_qemu.py` aplică/verifică și patchul 0003, idempotent.
Nu se execută imagini sau scripturi proprietare și nu se cere un controller fizic.

## Platformă și bootstrap

Guestul original `guest/smp/probe.asm` folosește loaderul existent neschimbat,
apoi descoperă RSDP/RSDT/MADT prin scanare și checksum. Sunt citite numai
înregistrările LAPIC enabled, nu numărul maxim de sloturi din topologie.
Configurația principală oferă patru sloturi și **două CPU efective**, cu APIC
ID **0 și 3**. QMP arată indexurile CPU **0 și 3**; nu există presupunerea că
AP-ul este CPU 1. Al doilea caz rulează TCG single-thread cu ID-urile 0/1.

BSP maschează PIC/LINT/timerul local și activează LAPIC. Copiază trampoline-ul
propriu la PA `0x10000` și trimite INIT assert/deassert, delay HPET de 10 ms,
apoi două SIPI vector `0x10`, separate de 200 us. Se așteaptă confirmarea AP cu
deadline, nu o întârziere presupusă drept succes. AP pornește în real mode,
încarcă propriul GDT, intră în protected mode, setează PAE/CR3/LME/PG și ajunge
în long mode la entry-ul publicat de BSP. Nu există intervenție host care să-i
seteze RIP, CR3 sau MSR-urile.

Comportamentul de INIT/SIPI, fixed delivery și EOI este cel standard, din QEMU
`hw/intc/apic.c`, `target/i386/helper.c` și documentația
[AMD Vol. 2, Local APIC/Interrupt Command Register](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual.pdf).
Nu este o specificație a AP-start-ului Sony sau a serviciilor VMMCALL.

## Harta memoriei guestului

| Regiune | Utilizare |
| --- | --- |
| `0x10000` | Trampoline real/protected/long mode al AP, sub 4 KiB |
| `0x18000` | Top temporar al stivei real-mode AP; stiva finală este distinctă |
| `0x60000..0x60fff` | Mailbox de coordonare al laboratorului |
| `0x61000..0x61fff` | Record și sentinele BSP |
| `0x62000..0x62fff` | Record și sentinele AP |
| `0x70000..0x78000` | Stivă AP, cu canar inferior |
| `0x80000..0x8afff` | Tabelele/IDT ale loaderului existent |
| `0x94000..0x98000` | Stivă BSP, cu canar inferior |

`protocol.inc` fixează ABI-ul. Headerul începe cu `P8SMP001`, urmat de state,
error, stage, mode, ID-uri BSP/AP, număr de CPU enabled, număr de intrări AP,
phase și INIT count. Entry-ul AP este la offset 48. Round/AP ACK/BSP ACK sunt
la offseturile 68/76/80. RSDP/MADT sunt la 96/104. Diagnosticul de eșec păstrează
slotul și adresa exactă a etichetei de diagnostic la 144/152. Primul eșec câștigă
atomic, iar detaliile se publică înainte de state=3.

State=1 este checkpointul core, state=2 este succesul final, state=3 este eșecul.
Hostul citește toate cele trei pagini cu vCPU oprite. ACK-urile de captură sunt
la `0x600f0` și `0x600f4`; nu sunt injectate evenimente sau rezultate de test.
Starea core este verificată înainte ca AP-ul să fie reinițializat pentru proba TSC.

Fiecare pagină CPU păstrează rol/ID, CPUID ID, online, GP/IPI/EOI count,
RSP inițial/ISR, bazele MSR și bazele observate în ISR, TPR/ISR, TSC și RIP-ul
faultului. Offseturile sentinelelor sunt `0x300` FS, `0x308` GS și `0x310`
KernelGS. BSP schimbă și o bază GS alternativă la `0x318` între runde, în timp
ce AP trebuie să-și păstreze propriile baze și date.

## IPI, stare per-CPU și limite

Sunt patru runde: BSP trimite vectorul **0x51** numai AP-ului, AP trimite
**0x52** numai BSP-ului. Handlerul verifică rolul/vectorul, numărul secvenței,
bitul ISR local, face EOI, verifică dispariția bitului și abia apoi publică ACK.
Se folosesc MFENCE și handshakes observabile. TPR este 0 pe BSP și 0x10 pe AP.

Ambele CPU execută trei scrieri necanonice independente în FS/GS/KernelGS.
#GP(0) trebuie să apară la instrucțiunea exactă și să lase bazele valide intacte.
FS/GS citesc markeri diferiți, iar ISR execută SWAPGS pentru markerul KernelGS
al CPU-ului propriu, apoi restabilește bazele. R12/R13 și canarii stivelor sunt
verificați. Hostul coroborează mailbox-ul cu registrele QMP, cele șase cadre
#GP(0), diagnosticele MSR cu CPU/index/value/RIP și ordinea destinațiilor/vectorilor
din trace-ul APIC. La resetul complet, această secvență rulează din nou.

**Toate acestea sunt la CPL0.** Nu există încă în acest guest intrare CPL3,
schimbare hardware de stivă prin TSS/IST, scheduler propriu sau salvarea unui
context FPU/SIMD de proces. Linux rămâne proba separată de OS/user-space.
Stivele separate și SWAPGS sunt reale; nu sunt prezentate drept servicii Sony.

## Defectul TSC/INIT și corecția

Offsetul `ps5lab_tsc_offset` adăugat anterior se află în zona curățată la reset,
în afara intervalului upstream `start_init_save..end_init_save`. `do_cpu_init`
reseta CPU și restaura numai acel interval, pierzând offsetul nostru. AP setează
TSC la `0x1234567800000000`, iar BSP folosește un tag diferit. După re-INIT/SIPI,
RDTSC și RDMSR 0x10 pe AP trebuie să păstreze tagul și progresul; BSP trebuie
să rămână neafectat.

Regula este documentată în
[AMD Vol. 3, RDTSC, rev. 3.36, p. 433](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf):
INIT nu modifică TSC. Patchul 0003 restaurează numai offsetul nostru în
`do_cpu_init`, cu diagnostic `CPU_LOG_RESET`. Nu mută câmpuri și nu schimbă
formatul de migrare. Resetul complet păstrează calea care curăță offsetul.

Primul scenariu face și QMP `system_reset`, apoi pornește din nou același guest.
TSC inițial nu mai trebuie să conțină tagurile artificiale, iar toate probele
se repetă. Aceasta verifică eliminarea **offsetului personalizat**, nu setează
o afirmație despre momentul exact zero al contorului de bază, frecvență reală,
sincronizare cross-core, migrare sau nested SVM.

## Scenarii și eșecuri explicite

| Scenariu | Așteptare |
| --- | --- |
| MT, ID 0/3, TSC INIT și reset complet | Core + TSC + reluare după reset reușite, exit 33 |
| TCG single-thread, ID 0/1 | Core reușit, exit 33 |
| Fără SIPI | Error 1 `ap-startup`, fără AP online, exit 35 |
| IPI trimis BSP-ului | Error 3 `ipi-target`, vector primit de rolul greșit, exit 35 |
| GS AP către stocarea BSP | Error 2 `per-cpu-isolation`, alias intenționat detectat, exit 35 |
| EOI omis pe AP | Error 4 `missing-eoi`, bit ISR rămas setat, exit 35 |
| Executabilul Phase 7 păstrat | Core trece; error 8 `tsc-lost-on-init`, exit 35 |

Un control negativ trecut înseamnă că eșecul așteptat a fost observat explicit;
nu înseamnă succes architectural al acelui caz. Un timeout sau o eroare de
transport nu satisfac niciun control. Deadline-ul host este 15 s per boot,
cu limite guest de 500 ms startup și 300 ms ACK; trace-ul monitorizat este
limitat la 32 MiB. SMP nu folosește icount și nu promite timpi sau loguri
byte-identice între rulări. Sunt reproductibile contractul și rezultatele.

Logurile păstrează și corecțiile de harness/build: DEFAULT ABS explicit și
MMIO prin registre de 64 biți pentru NASM, constanta corectă CPU_LOG_RESET,
selectarea CPU QMP după indexurile efective 0/3 și eliminarea `-no-reboot`
din cazul care cere deliberat reset complet. Acestea sunt distincte de
defectul măsurat în extensia QEMU TSC.
