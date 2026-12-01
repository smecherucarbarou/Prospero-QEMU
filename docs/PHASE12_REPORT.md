# Phase 12 — originea lui RAX și limita bootstrap Sony

Originea imediată este demonstrată: instrucțiunea originală
`ffffffff9ea92634: mov rax,[gs:0]` încarcă valoarea BIOS
`f000ff53f000ff53` din **LA 0 → PA 0**. INC-ul următor folosește adresa
necanonică `f000ff53f00103cf` și produce #GP(0). Aceeași istorie arhitecturală
se reproduce pe custom și upstream. Nu s-a demonstrat un defect QEMU.

Constatarea suplimentară este că datele capturii live selectează o cale care
consumă GS **înainte** de inițializarea GS prezentă mai târziu în kernel.
Prin urmare, GS zero explică accesul defect, dar nu stabilește singur cauza
fundamentală sau contractul corect de cold boot.

Lucrat la 15 noiembrie 2026, pe `experimental/phase3-boot`, pornind exact din
`aa74437f1119238f460d45536a0d32a8e2f27d15`, cu arbore inițial curat.
Commitul rezultat se obține cu `git log -1 --format=%H -- docs/PHASE12_REPORT.md`.
Nu s-a făcut push; `main` a rămas la `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.

## Captura și metoda

Autorizarea existentă din `evidence/phase11/authorization.json` este reutilizată.
Au fost executate numai captura raw autorizată, SHA-256
`c3f745e25dc25ee7afef89eb418b295b6334bbefe8aa17e6886483c35d78cddd`,
și loaderul original fără patchuri, SHA-256
`c9b1b1aa8d7575f0fa99e0e81889b8263ee46d4073bf72a96b45185cd7c2e887`.
Preflight-ul, copiile private, verificarea integrală a relocării și verificarea
originalelor din Phase 11 rămân active. Loaderul și kernelul nu au fost modificate.
Referința cu patch CFI nu a fost executată.

O rulare nouă a fost justificată deoarece Phase 11 nu avea toate bazele MSR,
starea înaintea producătorului RAX sau istoria per instrucțiune dintre entry și fault.
Rulările de diagnostic au păstrat aceleași inputuri și configurația PC/TCG/8 EPYC/
2 GiB, adăugând observare. Au existat și rulări preliminare în `runs/`; cele
selectate, complete, sunt identificate prin `manifest.json` și logurile launcherului.

Opțiunea `-BootstrapTrace` activează `one-insn-per-tb=on` și logurile
`cpu,exec,nochain,in_asm,int`. Sunt folosite breakpoints hardware, citiri RSP/QMP
și single-step pentru cei nouă pași inițiali și pentru producătorul lui RAX.
Nu există scrieri debugger în registre, MSR sau memoria guestului. Instrumentarea
schimbă granularitatea execuției TCG; nu este un test de performanță sau timing.
Frontiera coincide cu rulările Phase 11 fără această instrumentare.

`Remote.architectural_registers()` verifică XML-ul ABI oferit de QEMU și citește
pachetul cu GPR, RIP, EFLAGS, selectori, FS_BASE, GS_BASE, **k_gs_base**, CR0/2/3/4/8
și EFER. `k_gs_base` provine direct din RSP, nu din selector sau dintr-un RDMSR
injectat. Logul pasiv include și GDT/IDT/LDT/TR și descriptorii segmentelor.
Implementarea locală inspectată: `target/i386/gdbstub.c`, `gdbstub/gdb-xml/i386-64bit.xml`.

## Istoria exactă și starea arhitecturală

Sunt **106 încercări de instrucțiune**, dintre care **105 se retrag înaintea
primei excepții**. Fiecare instrucțiune din log este disasamblată și comparată
cu octeții inputului verificat. Continuitatea RIP, apelurile, salturile,
ramura condițională și return-ul sunt recalculate. Nu există alte excepții sau
intrări într-un handler înaintea INC-ului final.

Cele nouă instrucțiuni observate individual în Phase 11 erau doar prefixul
traseului. Phase 12 dovedește mai mult din traseul deja parcurs; **nu mută
frontiera de execuție** și nu reprezintă progres nou al inițializării kernelului.

În fiecare director `evidence/phase12/{custom,upstream}`:

- `bootstrap-history.json`: toate registrele cerute la loader entry, handoff,
  înaintea fiecăruia dintre cei nouă pași, înaintea citirii GS, înaintea INC-ului
  și la oprirea naturală după excepție. Include citirile relevante din memorie.
- `tables-*.bin`: tabelele fizice efective și hashul lor pentru fiecare snapshot
  cu paging activ. La loader entry paging este oprit.
- `qemu-trace.log`: starea CPU pasivă înaintea fiecăreia dintre cele 106 instrucțiuni
  și starea exactă la #GP/#DF, înainte de shutdown.
- `bootstrap-analysis.json`: istoria normalizată completă, traducerile recalculate,
  comparația producător/consumator, memoria citită și disasamblarea inițializării ulterioare.
- `gdb-transcript.json`, `qmp.json`, `launch.json`, `inputs.json`, `report.json`:
  transcript, argv, identități și rezultatul fără afirmații de OS boot.

Baza GS inactivă nu este tipărită de logul pasiv CPU. Între snapshoturile RSP,
valoarea ei este stabilită din citirile directe și auditarea tuturor instrucțiunilor
atinse: nu există WRMSR, WRGSBASE, SWAPGS sau încărcare GS pe acest traseu.
Această derivare este etichetată explicit în analiza JSON.

| Stare | Loader entry | Kernel handoff / până la fault |
| --- | --- | --- |
| RIP | `100020` | entry `ffffffff9e642a90`, fault `ffffffff9ea9263d` |
| CR0 | `11` | `80010011` |
| CR3 | `0` | `80000` |
| CR4 | `0` | `20` |
| EFER | `0` | `500` |
| FS_BASE / GS_BASE / KERNEL_GS_BASE | `0 / 0 / 0` | `0 / 0 / 0` |
| CS / SS / DS / ES / FS / GS | `8 / 10 / 10 / 10 / 10 / 10` | aceiași selectori; CS devine descriptor CS64 |

Valorile din tabel sunt hexazecimale. RFLAGS și toate GPR sunt în snapshoturi;
la primul fault RFLAGS=`6`, RAX=`f000ff53f000ff53`, CR2=`0`, CPL=`0`.
IDT este încă la baza `0`, limita `3ff`; kernelul nu și-a instalat handlerul
corespunzător. Livrarea excepției eșuează, urmează #DF și triple fault.
Acestea sunt consecințe, nu cauza pointerului inițial. Nu s-a executat un
handler Sony și nu există dovadă din această rulare despre SWAPGS-ul unui handler Sony.

## Proveniența lui RAX și verificarea paging

Tranziția observată direct, printr-un singur pas al instrucțiunii originale:

```text
RIP ffffffff9ea92634, RAX f92d142b70485cb4, GS_BASE 0
    65 48 8b 04 25 00 00 00 00   mov rax,[gs:0]
RIP ffffffff9ea9263d, RAX f000ff53f000ff53
    ff 80 7c 04 00 00            inc dword [rax+0x47c]
```

Numai RIP și RAX se schimbă în pasul producătorului. Valoarea anterioară din
RAX provine din citirea originală de la `ffffffffa1d0c310` la `ffffffff9e82b8a9`;
nu este valoarea invalidă consumată de INC și nu a fost inventată la handoff.
La handoff RAX conținea chiar adresa entry-ului, folosită de `jmp rax` al loaderului.

Octeții la LA zero și captura fizică PA zero sunt identici:
`53 ff 00 f0 53 ff 00 f0`. Interpretarea little-endian este exact valoarea
nouă a lui RAX; zona este tabela BIOS de vectori real-mode, nu date per-CPU Sony.

Walk-ul efectiv: CR3 `80000`, PML4[0] → `81000`, PDPT[0] → `84000`,
PDE[0] este o pagină mare de 2 MiB cu bază fizică zero. LA zero se traduce deci
în PA zero. KVA entry se traduce în PA `1e642a90`, iar KVA stivei și globalelor
se traduce în paginile corespunzătoare capturii. Mapările nu se schimbă între
handoff și fault, în afara biților hardware Accessed/Dirty.

Adresa INC `f000ff53f00103cf` este necanonică pentru LA48, deci nu există
un walk de pagini pentru ea. #GP(0) și CR2 neschimbat sunt rezultatul așteptat
arhitectural; CR2 zero nu este adresa accesată de INC.

## De ce GS zero nu este singura explicație a contractului lipsă

Traseul byte-verified este:

```text
btext 9e642a90 → 9edf8790 → 9ef80000 → 9ef80020
→ 9e94c350 (return) → 9e94c320
→ 9e82b880 → 9ea92630 → GS load → INC fault
```

La `ffffffff9e94c326`, o citire RIP-relative încarcă din globalul
`ffffffffa199b098` valoarea capturată `ffff8e775ff65780`. TEST este nenul;
JZ de la `ffffffff9e94c330` **nu** sare la `ffffffff9e94c345`, ci urmează
calea prin `ffffffff9e82b880` care ajunge la consumatorul GS. Valoarea globalului
este identică la handoff, înaintea producătorului și în inputul original.
Interpretarea drept cale de alocare este susținută de contextul referinței;
alegerea ramurii și toate adresele de mai sus sunt observate direct.

În aceeași captură există, mai târziu în `machine_init`, cod original verificat:

- `9edf8a77`: WRMSR FS_BASE=`0`;
- `9edf8a90`: WRMSR GS_BASE=`ffffffffa1fb8f00`;
- `9edf8a9b`: WRMSR KERNEL_GS_BASE=`0`.

**Aceste instrucțiuni nu sunt atinse.** Ele nu justifică setarea anticipată a
GS la acea adresă. Chiar primul qword capturat la `ffffffffa1fb8f00` este
`ffff8e7745201a40`, o adresă din afara intervalului KVA al capturii. Memoria
corespunzătoare în noul guest este zero, conform citirii runtime arhivate.
Un pointer canonic sau copierea unei structuri live nu constituie o stare
coerentă de thread/per-CPU/heap.

Metadata autorizată descrie o **captură live parțială**, cu 688 pagini de date
lipsă înlocuite cu zerouri, fără context CPU/MSR/page tables/heap complet.
Inputul nu este un executabil cold-boot. Loaderul nostru oferă tabele noi,
metadata și parametri goi, o stivă experimentală, și nu reface acest context.

Prerechizitul imediat este o stare coerentă pentru consumatorul GS atins.
**Nu este identificată complet modalitatea autentică de a o obține**: poate
exista un contract bootstrap timpuriu, ori un cold path cu date inițiale
corespunzătoare care nu ajunge aici înainte de inițializarea GS. Valoarea
globalului la cold boot și structurile cerute nu sunt stabilite de aceste dovezi.
Niciuna dintre aceste alternative nu a fost transformată într-un patch sau
într-un pointer „așteptat” inventat.

Clasificare: **incompatibilitate demonstrată între handoff-ul minimal și starea
live a capturii**. Nu se poate atribui exclusiv loaderului lipsa unui GS nonzero
fără contractul original; nu s-a dovedit un defect de traducere sau de CPU QEMU.

## Referința R0nov4, numai read-only

Checkout-ul rămâne la `429fe62d1f611f09a925354ab17f5ef65e1786bd`.
Modificările locale existente în `run.sh`, `serial.log` și imaginea raw au
fost păstrate; auditul de inputuri confirmă hashurile originale neschimbate.

Inițializarea arhitecturală obișnuită a trampolinei cuprinde CLI/CLD, GDT,
segmente, relocare, page tables, PAE/LME/PG, stivă și saltul la btext.
Scrierea MSR GS este o operație arhitecturală obișnuită, dar **conținutul**
creat de referință pentru ea este context experimental fabricat: scratch
pcpu, fake thread/proc și un pointer self. Referința scrie GS_BASE la acel
scratch și KERNEL_GS_BASE=`0`; nu restaurează o stare CPU originală capturată.

Separat, loaderul aplică un patch table înainte de handoff, inclusiv patchul
CFI documentat în Phase 11. `PATCH_COUNT` efectiv este **676**; comentariul
introductiv care spune 41 este depășit. Sunt prezente și substituții de
comportament/hypercall, date create pentru experiment și ascunderea ACPI prin
alterarea semnăturilor RSDP. Nimic din acestea nu a fost reprodus.

Comentariul referinței care atribuie Sony un GS setat înainte de entry nu este
o probă independentă a contractului loaderului original. Istoria și logurile
sale rămân asociate altui input și unui executabil istoric neidentificat;
nu validează handoff-ul actual. Audit: `evidence/phase12/reference-audit.json`.

## Control arhitectural independent

`guest/boot/gs-bootstrap-probe.asm` este un guest nou, independent de loaderul
Sony și de codul referinței. Același binar, SHA-256
`9fc211fbf1bc999ceaa9daf0e8c64e6497227307aaa7aa7c589bc42e9d5c2d5d`, rulează
pe custom și upstream. Verifică efecte în RAM proprie și cadre de excepție:

1. GS_BASE zero: GS:[0] citește PA zero sub identity mapping.
2. Pointer sintetic necanonic: INC produce exact #GP(0), CR2 rămâne sentinelul
   `13579000`. Handlerul verifică RIP/error și revine numai din acest test propriu.
3. GS pe alias virtual superior: două INC-uri produc efecte verificate în RAM
   proprie, înainte și după SWAPGS.
4. SWAPGS schimbă GS_BASE/KERNEL_GS_BASE, păstrând selectorul GS; RDMSR confirmă bazele.
5. GS canonic fără mapare: citirea produce exact #PF(0), CR2 devine adresa liniară.

Ambele rulări trec cu aceleași rezultate, fără triple fault. Recuperarea
excepțiilor există numai în guestul sintetic; kernelul Sony își păstrează toate
faulturile. **Nu există corecție QEMU nouă justificată de aceste rezultate.**

Referințe arhitecturale: [AMD64 System Programming, GS și KernelGSbase](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/24593.pdf),
[QEMU invocation, one-insn-per-tb și logging](https://www.qemu.org/docs/master/system/invocation.html).
Documentația arhitecturală nu este folosită pentru a ghici structuri Sony.

## Regresii și reproducere

`scripts/test-phase10.ps1` a trecut integral. Cele 88 teste Python/qtest
existente trec fără skip; rularea finală are **91 fără skip**, incluzând trei
teste pentru pachetul mixt de registre, respingerea unui ABI neașteptat și
walk-ul fizic al paginilor. Restul rezultatelor:

| Suită | Rezultat |
| --- | --- |
| Boot sintetic | 12 scenarii + repeat, trecut |
| MSR | 4 scenarii, trecut |
| Alpine | write/read/missing, scheduling și userspace, trecut |
| Persistent storage | persistare între booturi verificată |
| SMP | 6 scenarii, inclusiv controalele negative, trecut |
| CPL3 | scenariul normal și TCG single-thread, trecut |
| Framebuffer | 3 scenarii, trecut |
| Vulkan backend/bridge/queue/texture | **171/27/22/22** |
| Integrare boot | 5 scenarii + 2 CLI A/B, trecut |
| GS bootstrap nou | guest identic custom/upstream, trecut |

Loguri, rapoarte, hashuri și rulări selectate: `evidence/phase12/manifest.json`.
Imaginile proprietare complete și relocările de 103 MB rămân numai în `runs/`;
nu sunt comise. QEMU custom rămâne la SHA-256
`1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc`.
Nu s-a efectuat polling nou de controller fizic.

```powershell
# Nouă observație autorizată, cu validarea independentă a diagnosticului.
.\scripts\diagnose-gs-bootstrap.ps1 -Mode Custom `
  -AuthorizationRecord evidence\phase11\authorization.json
.\scripts\diagnose-gs-bootstrap.ps1 -Mode Reference `
  -AuthorizationRecord evidence\phase11\authorization.json

# Numai recalculare dintr-un run local complet existent.
.\scripts\diagnose-gs-bootstrap.ps1 -RunDirectory runs\<director-din-manifest>
python scripts\test-gs-bootstrap.py
```

Pentru recalcularea completă sunt necesare inputurile locale complete,
hash-verified, din `runs/`; arhiva Git conține numai dovezile limitate.

Pentru inițializare Sony autentică rămân necesare un contract documentat și
coerent de entry/cold boot sau contextul complet compatibil unei capturi live,
datele inițiale și memoria externă necesare, metadata/parametrii reali și apoi
implementări verificate ale dependențelor de platformă întâlnite. Această fază
nu dovedește banner, configurare de dispozitive, scheduler Sony sau SceSwapper.
Primul fault rămâne cel original; nu există un eșec nou ulterior raportabil.
