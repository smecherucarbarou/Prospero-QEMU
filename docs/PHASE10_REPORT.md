# Phase 10 — integrarea experimentală de boot

Raport din 13 noiembrie 2026. **Launcherul experimental omitea proprietățile
CPU care activează corecțiile TSC/MSR deja verificate.** A/B cu același guest
original confirmă scriere TSC ignorată înainte și TSC coerent plus transmisie
UART reală după corecție. Sunt testate atât infrastructura de observație, cât
și cele două scripturi CLI efective. QEMU nu a primit o corecție nouă de backend.

**Nu s-a executat un kernel/trampoline proprietar în această fază.** Există
imagini locale, dar nu există o declarație de utilizare permisă legată de
artefacte și nici un contract complet de cold-entry original validat.
Regresia Alpine confirmă execuție reală Linux; payloadul nou este cod original
de test, nu un OS Sony sau un substitut vizual.

## 1. Git și executabile

Bază `258c522db86a2d8aa751586502f0a5198c53c6cf`, ramură păstrată
`experimental/phase3-boot`. `main` rămâne la
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Commitul nou este indicat în
răspunsul final și prin `git log -1 --format=%H -- docs/PHASE10_REPORT.md`.
Nu se face push. Codul, testele și dovezile fazelor anterioare sunt păstrate.

Executabilul folosit este `build/qemu-display/qemu-system-x86_64.exe`, SHA-256
`1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc`, identic
cu Phase 9. Surse QEMU v11.0.0 fixate la
`98b060da3a4f92b2a994ead5b16a87e783baf77c`, cu overlay-urile existente 0001–0004.
Headless `build/qemu/qemu-system-x86_64.exe` și upstream separat rămân păstrate.
Hashurile tuturor executabilelor auditate sunt în `phase10-audit.json`.

## 2. Artefacte disponibile și proveniență

Auditul fixează referința la `429fe62d1f611f09a925354ab17f5ef65e1786bd` și
distinge obiectele Git de worktree-ul local: `run.sh` și `serial.log` modificate,
plus `kernel_raw.bin` untracked. Nu s-a făcut reset, rebuild sau execuție acolo.

| Artefact | Dimensiune / SHA-256 | Ce este verificat și ce lipsește |
| --- | --- | --- |
| `wp3_boot/kernel_raw.bin` | 65.224.704 / `ef8d1e12c8c32b1ce92e595ef056ba4743cf5904419fb23817e96268f88cccf4` | Existență și hash, nu lanț complet de proveniență sau autorizare de execuție |
| `wp3_boot/trampoline.elf` | 23.516 / `4969dd7709136d60bb12db15c9ca586d511b8245735fe3800c2dcf19c98600da` | Artefact public tracked, sursă disponibilă; sursa aplică patchuri și reconstruiește stare, deci nu este un loader neutru |
| `serial.log` local | 59.794 / `a724e4488ca3107cba2c9b6375c80ab2f14de04b150a37b51c17a1bc53054ac8` | Text istoric păstrat; executabilul și argv efectiv care l-au produs nu sunt hash-bound |
| Captură live `research/kernel-1360/kernel-13.60-live.bin` | 103.546.880 / `c3f745e25dc25ee7afef89eb418b295b6334bbefe8aa17e6886483c35d78cddd` | Hashul corespunde metadata locale; metadata declară captură live cu 688 pagini lipsă zero-filled, nu imagine cold-boot |
| `build/phase4/input/kernel-mapped.elf` | 103.550.976; hash complet în audit | Wrapper istoric existent, doar inventariat/hashuit; nu a fost reconstruit sau executat |

Nu au fost descărcate imagini, extrase chei, decriptate containere ori ocolite
DRM, secure boot sau autentificare. Licența surselor publice ale referinței nu
stabilește automat dreptul asupra imaginii kernel untracked. Hashul stabilește
identitatea octeților, nu utilizarea permisă. Nicio declarație afirmativă nu a
fost inventată pentru acele imagini. Auditul verifică hashurile înainte și după
întreaga suită; toate fișierele originale sunt neschimbate.

## 3. Diferențele configurației

| Element | Referință: script/sursă publică și limite | Mediul propriu măsurat |
| --- | --- | --- |
| QEMU/machine | Executabil istoric neidentificat; `-M pc` fără versiune fixată | Hash de mai sus; `pc-i440fx-11.0` |
| CPU/topologie | `EPYC`, `-smp 8` în script; identitatea runtime neconfirmată | EPYC, opt-in strict/coherent, 8 CPU configurate; doar BSP execută noul payload |
| Instrucțiuni | RDMSR/WRMSR/RDTSC și long mode asumate; instrucțiuni platformă/hypervisor substituite | Cod original execută CPUID, RDMSR/WRMSR, RDTSC, SWAPGS și handoff long mode; CPL3/SMP sunt verificate separat în regresii |
| RAM/mapări | `2G`; DMAP inițial 1 GiB în trampoline | 2 GiB; probe explicite DMAP 1 și 4 GiB |
| MSR | Politica exactă a executabilului istoric este necunoscută | TSC coerent; MSR neimplementat 0x1dd produce #GP(0), fără read-zero fictiv |
| FS/GS/KernelGS | Sursa pregătește fake pcpu, GS `ffffffff80099000`, KernelGS zero | Alias INFO propriu prin FS/GS, KernelGS și SWAPGS; nu structura originală de pcpu |
| Handoff | Copie la `1e3f0000`, parametri `9b000`, metadata `22224000`, RSP `97000`, CS `18`; patch table/stare reconstruită | Loader propriu neschimbat; ABI P5LAB001, RDI `90000`, RSP `98000`, CR3 `80000`, CS `08` |
| Interrupturi/ACPI | Sursa corupe semnături RSDP, dar logul istoric conține ACPI; combinația runtime exactă nu este dovedită | ACPI păstrat, excepții și QMP capturate; probele anterioare validează INIT/SIPI/IPI/EOI/timere |
| UART/logging | Putc patchuit spre debugcon 402; fișierul se numește `serial.log`, COM1 este `null` în scriptul local | Canale distincte COM1, debugcon 402 și modelul Titania TX fizic prin DMAP |
| Device-uri/firmware | Default PC și BIOS local; exacta instanță istorică necunoscută | Default PC plus Titania explicit; BIOS hash, PCI, memory tree și topologie capturate |
| Diagnostic | `run.sh` suprimă stderr și poate opri după liniște | Limite de timp/trace, loguri de erori păstrate, registre oprite coerent, breakpoints hardware și primul pas real |

Template-ul `configs/boot/reference-1360.json` folosea anterior INFO/RSP
`90000/98000`, valorile ABI-ului nostru. Acum descrie explicit câmpurile sursei
de referință `9b000/97000`, stack dword/modulep/physfree și GS, cu statut
**audit-template-only**. Aceasta corectează descrierea configurației; nu validează
un contract original și nu modifică loaderul sau kernelul referinței.

## 4. Experimentul permis și primul cod executat

Au fost scrise `guest/integration/kernel.asm` și un observator read-only bazat
pe clientul RSP propriu, revizuit din arhiva anterioară. Se refolosește loaderul
original al proiectului. QEMU/GDB nu scriu instrucțiuni, RIP, registre sau patchuri
în guest. Hostul folosește numai breakpoint hardware, citire, single-step,
pause/resume și ACK-ul de captură.

La adresa loaderului `100020` sunt capturate EAX `2badb002`, EBX nenul și octeții
CLI originali. După pas, RIP crește cu unu. La `ffffffff9e642a90`, octeții NOP
proprii corespund sursei; pasul duce RIP la `ffffffff9e642a91`. Octeții rămân
identici după ambele observații. Acesta este primul cod al **payloadului nostru**,
nu prima instrucțiune a unui kernel Sony.

Înainte de inițializarea payloadului se capturează întreaga copie fizică
relocată, cu hash egal cu inputul. Sunt confirmate RDI/RSP/CR3, CR0.PG,
EFER.LMA, CS64 și bytes P5LAB001. Ulterior payloadul confirmă CPUID, aliasurile
FS/GS/KernelGS, TSC și MMIO Titania. Cel mai îndepărtat milestone nou este
**transmisie fizică Titania prin DMAP după handoff și TSC coerent**, în cod
original. Nu este boot OS complet.

## 5. Prima divergență și corecția

`scripts/launch-kernel.py` selecta simplu `EPYC`. În QEMU-ul nostru, TSC coerent
și politica MSR strictă sunt opt-in. Așadar launcherul ignora corecțiile deja
verificate, deși profilul configurabil le activa.

Cu același loader și kernel original:

| Caz | Dovezi și rezultat |
| --- | --- |
| CPU vechi | Scrierea MSR 0x10 este logată `policy=ignore`; RDMSR întoarce zero, RDTSC nu reflectă high-word `12345678`; payloadul declară eșec la etapa 2 |
| CPU corectat | RDMSR/RDTSC reflectă valoarea scrisă în ordine; aliasurile sunt valide și transmisia Titania reală se încheie; etapa 4, exit 33 |
| MSR 0x1dd legacy | Read-zero acceptat, înregistrat explicit ca eșec al probei; nu este succes de serviciu |
| MSR 0x1dd strict | #GP(0) la RDMSR original, CPL0; fără continuarea bootului și fără UART |
| DMAP 1 GiB | #PF(0) la citirea UART, CR2 `ffff8e77c101010c`; același payload funcționează cu maparea de 4 GiB |

Ultimul caz este o diferență de configurație demonstrată, nu un defect QEMU.
0x1dd rămâne o dependență neimplementată pentru modelul testat; nu i s-au
inventat semantica sau valoarea. Rezultatul reproduce o condiție hardware
relevantă frontierei istorice din Phase 7, fără a relansa acel kernel.

Corecția minimală de integrare centralizează CPU policy în
`kernel_cpu_argument()`, folosită de launcher și experiment. Activează
`x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on`, **funcționalități deja existente**.
Nu este o nouă implementare a TSC, un nou defect upstream sau o demonstrație
de compatibilitate Sony. [AMD OSRR Family 17h](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf)
documentează TSC read/write; [Multiboot](https://www.gnu.org/software/grub/manual/multiboot/multiboot.html)
documentează handoff-ul inițial, separat de ABI-ul nostru high-entry.

Nu se atribuie acestei corecții rezolvarea mesajelor istorice `lapic: calib
failed` sau `invalid tsc freq`: executabilul referinței nu este identificat,
iar cauza acelor mesaje nu a fost reprodusă cu intrări autorizate.

## 6. Testarea scripturilor CLI efective

Pentru a testa și contractul fix al launcherului, payloadul propriu este
completat explicit cu zero până la 65.224.704 bytes. Se creează un wrapper
ELF32 propriu, cu codul loaderului nemodificat. Nu se preiau octeți dintr-o
imagine proprietară. Vechea sursă CLI vine din commitul de bază al proiectului,
nu din referință. Cele două scripturi primesc exact aceleași hashuri de imagini.

Vechea CLI nu ajunge la UART, iar CLI corectată produce
`INTEGRATION:physical-uart-via-dmap`. Ambele observații sunt limitate la două
secunde și păstrează `full_boot_verified: false`. Oprirea la timeout nu este
un succes de boot. Cele cinci probe separate cu ACK confirmă exact motivul
diferenței și sursa octeților executați.

Launcherul corectat copiază inputurile în directorul privat al experimentului
și revalidează hashurile înainte de execuție. Solicită `--input-record` cu
proveniență și utilizare permisă legate de cele două hashuri. Aceasta păstrează
o declarație, nu dovedește automat legalitatea sau acceptabilitatea unui
loader. Recordul afirmativ folosit în test descrie exclusiv codul nostru.
Testele resping lipsa provenienței, hash schimbat și overwrite al unui snapshot.

## 7. Referința și milestone-urile istorice

Logul păstrat conține `SIE CONFIDENTIAL`, Build ID `99dd70d51abadddd`,
`Device configuration finished.` și frontiera
`sx_slock(allproc): SceSwapper has nonsleeping lock`. Conține și erori de
creare thread, alocare și calibrare. Aceste mesaje rămân observații de text
într-un mediu cu patchuri extinse, nu dovezi ale schedulerului/userlandului
funcțional și nici ale execuției echivalente pe QEMU-ul nostru.

Arhiva Phase 7 păstrează separat o dovadă istorică limitată de entry; această
fază nu o reexecută și nu o extinde. Prima divergență a unui **nou boot Sony**
nu poate fi determinată, deoarece nu s-a efectuat un astfel de experiment.

## 8. Regresii și dovezi

| Suită | Rezultat final |
| --- | --- |
| Python/qtest | 84 fără skip; baseline 80 |
| SMP | 6 scenarii, inclusiv cele patru negative existente |
| Privilegii | 2 rulări, CPL3 pe ambele vCPU, TSS/RSP0/IST și context switch |
| Boot sintetic | 12 scenarii plus repeat |
| MSR | 4 scenarii |
| Alpine | 3 scenarii: Linux real, scheduling/userspace, VirtIO persistent, shutdown normal |
| Framebuffer | 3 scenarii |
| Vulkan backend/bridge/queue/texture | 171 / 27 / 22 / 22 |
| Integrare nouă | 5 așteptări hardware/handoff plus 2 observații A/B ale CLI efective |
| Controller | implementare/audit pasiv păstrate, fără test fizic sau reconectare |

Validatorul respinge intenționat magic/adresă de loader greșite, pas de
instrucțiune absent, octeți modificați, relocare diferită, stivă greșită,
long mode absent, lipsa UART, TSC incorect și cod de excepție fals. Fixture-urile
provin din capturi reale cu hashuri. Recorderul recalculează dovezile noi,
SMP/CPL3 și Alpine, verifică A/B identic și păstrarea referinței și a QEMU-ului.

Manifestul din `evidence/phase10/manifest.json` include sursele testate,
configurații, argv, SHA-256, transcripturi GDB, raw mailbox/handoff, loguri
serial/CPU/MMIO, registre și rezultatele regresiilor. Imaginile proprietare nu
sunt copiate în dovezi. Rulările păstrează separat inputurile originale proprii
și capturile fizice complete de relocare.

## 9. Blocaje și următorul experiment concret

Rămân lipsa utilizării permise documentate pentru intrările proprietare,
contractul cold-entry original, starea live coerentă, serviciile hypervisor,
MSR/platformă neimplementate, SoC PCI/IRQ, storage/filesystem, procese de sistem,
secure processor/mailbox și GPU/serviciile grafice originale. Referința înlocuiește
multe dintre aceste comportamente cu patchuri; nu le furnizează o specificație.

FPU/SIMD preservation, CR3 per task și TLB shootdown **nu sunt prerechizite
pentru experimentul integer-only și handoff-ul măsurat aici**. Rămân importante
pentru context switching mai general, dar nu au fost prioritizate înaintea
defectului de integrare demonstrat.

Următorul experiment permis recomandat: **boot FreeBSD amd64 open-source prin
loaderul oficial nemodificat**, cu 2 CPU, 2 GiB, consolă serială și captură QMP/GDB
la entry. Criterii: loader → kernel → root/user-space → shutdown, urmate de
compararea CPUID/MSR și a metadata cold-entry cu probele originale. Acesta ar
testa o infrastructură de boot relevantă fără reconstrucție de imagine live sau
substituții de securitate și fără a deduce compatibilitate Sony.

Reproducere și limite: [BOOT_INTEGRATION.md](BOOT_INTEGRATION.md).
