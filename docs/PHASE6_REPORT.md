# Phase 6 — boot real Linux, scheduling, storage și user-space

Raport din 13 noiembrie 2026. **Da: un sistem de operare open-source real a
pornit pe QEMU-ul propriu**, prin firmware/bootloader, până la init/OpenRC,
login și procese user-space. **Nu este boot PS5** și nu este o demonstrație
de compatibilitate cu sistemul Sony.

## 1. Surse și configurație exactă

- Bază proiect: `4b9e449bf06a37133d2a3d811f1a66c953d16796`, ramura
  `experimental/phase3-boot`. `main` este neschimbat la
  `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.
- QEMU: sursa fixată `98b060da3a4f92b2a994ead5b16a87e783baf77c`, v11.0.0,
  plus overlay-urile existente UART/IRQ/TSC. Buildul incremental a reușit;
  executabilul SDL/pixman păstrează exact hashul din Phase 5:
  `459a53dbc5628dcc3404fb313474846b2eb74daf635f6e58d7e8f29e66b07b1e`.
- Guest: ISO oficial Alpine Linux **3.24.4 x86_64 virt**, kernel
  **6.18.60-0-virt**, OpenRC **0.63.2**, ISOLINUX **6.04**. ISO de 70.254.592
  octeți, SHA-256
  `157d353f8e54252cad2d9812a0d56bb7fa2231fc154a110e1d180d7480ef8b4f`.
  Se folosesc binarele distribuite oficial, fără recompilare/patchuri Linux;
  proveniența și linkurile surselor sunt în [REAL_OS_BOOT.md](REAL_OS_BOOT.md).
- Mașină: `pc-i440fx-11.0`, EPYC, TCG multithread, **2 vCPU, 512 MiB RAM**,
  CD IDE, UART 16550 și disc VirtIO raw **64 MiB**. Rețeaua guest este absentă.
  Opțiunile CPU experimentale TSC/strict-MSR nu sunt activate pentru Linux.
- Host observat: Windows 11 Pro 10.0.26300, Intel i7-10700 (8C/16T), aproximativ
  16 GiB RAM, RTX 5060 Ti, driver Windows 32.0.16.2124. Detalii: `host.json`,
  `suite/environment.json`, iar fiecare `launch.json` include SHA-256 SeaBIOS.

## 2. Bootul autentic demonstrat

SeaBIOS pornește ISO-ul nemodificat. ISOLINUX încarcă kernelul și initramfs
Alpine; Linux inițializează paging, allocator, ACPI, drivere și procesoarele.
Alpine montează rootul live tmpfs și modloop squashfs, apoi pornește init PID 1,
OpenRC și login. Scriptul nostru este transmis **după** acest boot normal.
Nu înlocuiește `/init` și nu simulează un OS. Nu este folosit loaderul sintetic.

CR0.PG, CR3, CR4.PAE și EFER.LMA sunt verificate din QMP pentru ambele vCPU.
Hărțile user-space și executabilul BusyBox real sunt păstrate din procfs.
Sunt păstrate tabelul ACPI APIC/FACP, enumerarea PCI, harta memoriei și dmesg.
Aceste probe susțin execuția efectivă, separat de mesajele seriale de inițializare.

## 3. Threaduri kernel și procese user-space

**Da, au executat ambele categorii.** Patru procese BusyBox/sh CPU-bound au
runtime și timeslice-uri crescătoare, comutări involuntare și evenimente reale
`sched_switch`. Trace-ul confirmă execuție pe ambele vCPU. Threadurile kernel
sunt identificate prin `Kthread: 1`, au delte runtime/timeslice pozitive și sunt
corelate cu același trace. Init, serviciile OpenRC și getty/login sunt reale.

| Boot / scop | Threaduri kernel cu progres măsurat | Context-switch delta | LOC CPU0 / CPU1 |
| --- | ---: | ---: | ---: |
| Scriere pe disc | 12 | 9.557 | 5.202 / 5.337 |
| Citire după repornire | 10 | 8.737 | 5.149 / 5.073 |
| Control fără disc | 11 | 8.673 | 4.940 / 4.947 |

Fereastra include și serializarea probelor/procfs; aceste valori nu sunt un
benchmark sau o frecvență hardware PS5. Clocksource-ul guest observat este TSC.
Ringul de trace este limitat, astfel că nu se revendică păstrarea tuturor fork-urilor.

## 4. Root, filesystem și block I/O

Rootul Alpine este **tmpfs live**, nu un root instalat pe disc. Discul de date
este formatat FAT32 de guest, montat read/write, apoi demontat înainte de oprire.
Verificarea de dimensiune/serial limitează formatarea la imaginea scratch creată
exclusiv de harness; nu sunt accesate discuri fizice sau imagini ale utilizatorului.

Guestul scrie un nonce primit de la host și **1.048.576 octeți aleatori**, face
sync și fsync explicit pe fișiere. QMP consemnează în prima probă
**2.109.952 octeți scriși, 1.050.624 octeți citiți și 2 flush-uri**.
Hostul citește independent structurile FAT32 din imagine după închiderea QEMU
și compară nonce-ul și SHA-256 al tuturor datelor, fără a executa un utilitar guest.

La a doua pornire, ISO-ul montează același disc **fără reformatare** și citește
același conținut. Contoarele QMP cresc cu **1.059.328 octeți citiți**.
Hashul datelor coincide în ambele guesturi și în citirea host:
`35b2d9b7f084b571c26646dfec2407b74a75ca9dc5aba4fe1cd184d38dc266b9`.
Scrierile mici de metadata la montare/demontare sunt înregistrate separat;
nu se pretinde că întregul disc rămâne byte-identic între porniri.

Fără discul VirtIO, Alpine pornește și scriptul raportează explicit
`missing-block-device`. Controlul nu este contabilizat drept succes storage.
Toate trei cazurile execută `poweroff` normal, ajung în starea QMP `shutdown`
cu `guest=true,reason=guest-shutdown`; abia apoi hostul trimite `quit` și QEMU
iese cu **0**. Evenimentele celor două acțiuni sunt distincte în arhivă.

## 5. Îmbunătățiri ale arhitecturii de boot/QEMU

Nu a fost necesară schimbarea codului C QEMU: componentele PC existente au
fost suficiente. Îmbunătățirea este traseul real, configurat și verificat:
boot firmware/ISO separat de ABI-ul sintetic; SMP/TCG fără icount determinist;
disc VirtIO cu write-cache explicit; verificare flush, blockstats și FAT32;
serial bidirecțional cu framing; observarea opririi înainte de quit.

Harnessul nou are deadline/log limits, procese copil deținute, captură CPU la
eșec, arhivă guest cu decodare validată și un manifest de surse/hashuri.
Datele sunt păstrate între cele două booturi, iar fiecare suită creează un disc nou.
Niciun registru PS5 necunoscut nu a primit o semantică inventată sau succes fictiv.

## 6. Diferențe față de PS5 13.60

[Registrul pe categorii](PHASE6_DEPENDENCIES.md) clasifică CPU/MSR, VM, contractul
bootloaderului, timere/IRQ, PCI/MMIO, scheduler, storage/FS, PSP/mailbox, graphics
și input. Rămân nevalidate contractul Sony cold-entry, CPUID/MSR/hypercalls,
starea per-CPU și memoria rezervată, topologia IRQ/SoC, PSP/ICC/CCP, storage-ul
și serviciile originale, GPU MMU/cozi/pachete/shadere și protocolul input guest.

Milestone-ul extern R0nov4 până la SceSwapper aparține mediului său patchuit și
stării reconstruite. Nu a fost reexecutat aici și nu este atribuit mașinii
noastre. SYSINIT sau mesajul `Device configuration finished.` nu dovedesc un
scheduler ori userland Sony funcțional. **Zero patchuri originale eliminate
verificat** prin acest experiment Linux. Nu se execută imagini proprietare.

## 7. Graphics și controller

Cele **3 cazuri grafice** existente trec: 640×480 cu stride padded, 800×600 și
controlul fără display. Pixelii produși de guest, scanoutul QMP și consumatorul
Vulkan cu readback sunt păstrate. Backendul are **171 verificări**, bridge-ul
**27**, coada **22**, texturile **22**, plus proba Vulkan originală.
Phase 6 nu a repetat observarea vizuală a ferestrei SDL; dovada vizuală rămâne
cea arhivată în Phase 5. Nu există randare PS5.

Implementarea XInput și diagnosticele rămân păstrate. **Nu există test fizic
nou și nu s-a cerut reconectarea Xbox One S.** Captura anterioară nu conține
evenimente XInput; inputul fizic și bridge-ul guest rămân neconfirmate.

## 8. Teste și evidență exactă

- Înainte de modificări: **63 teste Python/qtest**, 12 scenarii sintetice,
  3 cazuri grafice, verificările native și proba Vulkan au trecut.
- După modificări: **69 teste Python/qtest fără skip** (63 păstrate + 6 noi),
  cele 5 moduri de probe hardware și controale trec. Suita sintetică păstrează
  **12 așteptări**, plus repetarea cu aceeași amprentă a erorii.
- OS final: **3 așteptări îndeplinite**, 26 verificări în cazul write,
  25 în read și 19 în missing, în total **70 verificări de caz**.
  Sunt două succese storage și un control negativ explicit; toate trei sunt
  booturi Linux cu scheduling/user-space verificat și oprire normală.
- Graphics/native: rezultatele de la punctul 7 sunt extrase din rulările
  Phase 6, nu doar copiate din rezultatele istorice. Executabilul QEMU are
  exact același SHA-256 ca în Phase 5; `main` și sursele grafice sunt păstrate.

Arhiva este evidence/phase6/manifest.json (`evidence/phase6/manifest.json`, excluded local research artifact).
Include serial brut, QMP, CPU, blockstats, procfs, scheduler trace, dmesg,
scriptul exact și hashurile surselor. `host.json` identifică mediul; directoarele
`os/write`, `os/read`, `os/missing`, `native`, `graphics` și `synthetic-boot`
păstrează probele. ISO-ul, executabilele și discurile rămân local în directoarele
ignorate; nu sunt distribuite în commit. Comenzi exacte: [REAL_OS_BOOT.md](REAL_OS_BOOT.md).

## 9. Eșecuri păstrate și corectate

Patru încercări write nereușite sunt păstrate în `evidence/phase6/failures/`:

1. Calea serialului VirtIO din sysfs era greșită. Eșecul guest este în serial;
   conexiunea a fost închisă ulterior când am oprit numai procesul nostru de test.
   Calea corectă este `/sys/class/block/vda/serial`.
2. ISO-ul nu include `taskset`. Workload-ul folosește acum patru procese pe două
   vCPU, fără pachete suplimentare; distribuția este verificată în trace.
3. Bootul și storage-ul funcționau, însă oprirea procesului făcea observarea
   evenimentului QMP insuficientă. `-no-shutdown` păstrează starea guest finală
   pentru verificare înainte de quit.
4. `sync` pe FAT32 nu a produs un flush în contoarele QMP. Am păstrat verificarea
   strictă și adăugat `fsync` pe fișiere; rularea finală arată două flush-uri.

Parserul serial tratează acum markerii fragmentați și mai mulți markeri într-un
singur recv; testele resping eșecul fragmentat, nonce greșit, arhive ambigue/
nesigure și lanțuri FAT corupte. Nicio încercare eșuată nu este reclasificată
drept boot OS validat complet. `regression-and-flush-diagnostic.log` conține
regresiile grafice/native reușite și controlul flush nereușit dinaintea corecției;
`real-os.log` și `final-regression.log` sunt rezultatele finale reușite.

## 10. Commit și păstrarea progresului

Livrarea este comisă local pe `experimental/phase3-boot`, fără push. Hashul
commitului este comunicat în răspunsul final și se poate obține cu:

```powershell
git log -1 --format=%H -- docs/PHASE6_REPORT.md
```

Manifestul leagă conținutul testat de hashuri de sursă; câmpul source_commit din
environment este baza `4b9e449...`, deoarece noile fișiere erau încă necomise în
timpul testului. Noul commit conține acele surse verificate și probele rezultate.

## 11. Următorul milestone concret

Boot al unui OS open-source instalat pe un **disc separat nou**: firmware →
bootloader de pe disc → kernel → root persistent → serviciu user-space non-root,
cu aceeași verificare de scheduling/I/O și teste de reset/eroare storage.
Acesta va extinde compatibilitatea PC; compatibilitatea PS5 rămâne o cercetare
distinctă, dependentă de documentație și intrări autorizate.
