# Phase 7 — compatibilitate CPU verificată și comparație precisă de boot

Raport din 13 noiembrie 2026. **A fost implementată, compilată și verificată o
corecție arhitecturală reală în QEMU TCG:** scrierile necanonice în FS_BASE,
GS_BASE și KERNEL_GS_BASE produc #GP(0), înainte de modificarea stării, în modul
strict. Un comparator nou analizează numai loguri/metadate existente, fără
execuție de imagini proprietare. Regresiile Linux/graphics/Vulkan trec.

## 1. Commituri și proveniență

- Baza proiectului: **`0e800f27785e969aefff225a711d10abdb3c287a`**.
- Ramura: `experimental/phase3-boot`. `main` rămâne la
  `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.
- QEMU: **v11.0.0**, sursa
  `98b060da3a4f92b2a994ead5b16a87e783baf77c`, overlay-urile existente plus
  `0002-tcg-canonical-segment-msr.patch`. Buildul incremental a recompilat
  `target/i386/tcg/system/misc_helper.c` și a linkat executabilul SDL/pixman.
- SHA-256 executabil înainte:
  `459a53dbc5628dcc3404fb313474846b2eb74daf635f6e58d7e8f29e66b07b1e`.
- SHA-256 executabil după:
  `7762dd45725e7c17e49ad38bb64cd9db2a4db3f0754a1024176e9e6f4976bf09`.
  Copia înainte este păstrată local în `build/phase7-baseline`; vechiul
  executabil headless este neschimbat.
- Referință statică: R0nov4
  `429fe62d1f611f09a925354ab17f5ef65e1786bd`; obiectele Git și logul local
  modificat sunt tratate separat. Referința nu a fost resetată sau relansată.

Noul hash de commit este comunicat în răspunsul final și se identifică prin
`git log -1 --format=%H -- docs/PHASE7_REPORT.md`. Manifestul leagă sursele
necomise în timpul testării de hashurile lor exacte; nu pretinde că testele
ar fi pornit deja de pe un commit creat ulterior. Nu este efectuat push.

## 2. Principalele diferențe de compatibilitate

[Matricea completă](PHASE7_COMPATIBILITY.md) acoperă toate categoriile cerute,
cu sursa, comportamentul implementat, lipsa și următorul test pentru fiecare.
Diferențele decisive rămân:

- contractul Sony cold-entry/preload, descriptorii memoriei, starea per-CPU și
  pointerii rămași din capturi live;
- CPUID/MSR/debug/hypercalls specifice platformei, inclusiv MSR 0x1dd;
- topologia SoC PCI/MMIO/IRQ și serviciile PSP/ICC/CCP/mailbox;
- controllerul de stocare, filesystem/root și serviciile de sistem originale;
- allocatorul, lock invariants, thread/proc/system-process initialization Sony;
- GPU VM/cozi/pachete/shadere/coerență și input guest original.

PC ACPI, VirtIO, FAT32 și framebufferul nu sunt echivalente PS5. Mai multe
substituții R0 evită funcționalitate originală: G18 transformă absența bridge-ului
în ENOMEM, G28 evită panica de vector și lasă IRQ neconectat. Niciuna nu dovedește
un model de dispozitiv sau un scheduler Sony funcțional.

## 3. Îmbunătățirea hardware implementată

Sursa QEMU anterioară atribuia direct bazele celor trei MSR-uri. Proba A/B a
confirmat în executabilul Phase 6 prima scriere FS_BASE necanonică acceptată:
`0x0000800000000000`, fără #GP, cu readback identic. Aceeași probă a ieșit explicit
cu 35; timeoutul nu este folosit ca dovadă a diferenței.

Corecția verifică sign-extension la lățimea VA a CPU înainte de atribuire și
folosește traseul existent #GP(0). Modul `x-ps5lab-strict-msr` este opt-in;
implicit rămâne comportamentul anterior. Logul respingerii include MSR,
valoare, RIP, index vCPU, lățime VA și motivul. Nu se inventează registre Sony,
nu se adaugă răspunsuri zero/succes pentru MSR/hypercalls necunoscute.

Regula FS/GS/KernelGS este documentată în
[AMD Family 17h OSRR, pp. 120–121](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf).
Detaliile lățimii CPU versus modului paging sunt în
[PHASE7_VALIDATION.md](PHASE7_VALIDATION.md). Validarea LA57 este un profil
experimental, fără a pretinde că PS5 utilizează paging cu cinci niveluri.

## 4. Dovezi pentru corecție

Loaderul și payloadul A/B sunt **byte-identice**, verificate prin SHA-256.
Guestul este scris independent în NASM; nu conține un kernel sau patch Sony.
Hostul citește mailbox-ul fizic cu vCPU oprit și cere concordanță cu trace-ul CPU.

| Caz | Rezultat măsurat |
| --- | --- |
| Executabil vechi, EPYC strict/48 | Prima valoare invalidă este acceptată; eșec arhitectural explicit, exit 35 |
| Executabil nou, EPYC strict/48 | 18 înregistrări verificate: 12 scrieri valide + 6 respingeri #GP(0), stare păstrată |
| Executabil nou, EPYC-Rome strict/48 | Aceleași verificări trec |
| Executabil nou, EPYC+LA57 strict/57 | Limitele 57-bit și CPUID VA width concordă; aceleași verificări trec |
| Executabil nou, EPYC legacy | Comportamentul vechi rămâne observabil: prima scriere invalidă acceptată, exit 35 |

În toate cele trei cazuri strict reușite, FS/GS citesc markeri reali din memoria
guest, iar două SWAPGS selectează și restabilesc bazele. Cele șase mesaje de
respingere corespund exact MSR/valoare/RIP/CPU/lățime din mailbox; trace-ul QEMU
conține cele șase cadre #GP(0) la RIP-ul testat. Fiecare caz strict iese cu 33.
Proba dedicată are un vCPU: izolarea acestor baze între AP-uri este următorul test,
nu un rezultat dedus din faptul că Alpine pornește două procesoare.

## 5. Comparația de boot

Comparatorul `compare-boot-traces.py` verifică hashurile intrărilor, distinge
observații printate, erori, excepții și dovezi coroborate și produce diferențe
pentru fiecare pereche. Comparația arhivată se reproduce cu exact același JSON
pe acest workspace. Nu execută guesturi sau scripturile de referință.

| Intrare | Ce arată logurile/artefactele | Ultimul milestone de execuție coroborat de comparator |
| --- | --- | --- |
| Referința locală R0nov4 | SIE/build ID, device configuration, erori timer/thread, frontieră terminală SceSwapper | Niciun subsistem funcțional coroborat prin artefacte suplimentare; markerii rămân observații printate |
| QEMU experimental, arhivă istorică | Nouă pași debugger contigui și efect BDA 0000→3412; apoi #GP(0), RIP ffffffff9ebe1975, RCX 1dd | Entry istoric limitat; nu SYSINIT, scheduler sau user-space |
| Guest sintetic, executabil nou | Handoff/long mode, GS/TSC, DMAP Titania, trace MMIO, console și exit concordante | Device configuration în sensul probei proprii, nu OS boot |
| Alpine, executabil nou | CPU/VM/ACPI, threaduri, scheduling, filesystem/block I/O, user-space și oprire QMP | Clean shutdown după execuție OS verificată |

În logul de referință sunt **68 de linii diagnostice**, dintre care **16 linii**
clasificate thread-creation failure, și o frontieră terminală nonsleeping-lock.
O linie poate concatena mai multe mesaje; acestea nu sunt numere de defecte
hardware independente. Hashul exact al executabilului referinței nu este
disponibil din acel log și rămâne necunoscut. Reproducerea de către utilizator
este respectată; lipsa artefactelor suplimentare nu este transformată în dovadă
că nu a executat kernelul. Limita este ce poate demonstra comparatorul read-only.

## 6. Compatibilitate Sony demonstrată independent în această fază

**Nu s-a demonstrat compatibilitate Sony nouă în Phase 7.** Corecția este pentru
arhitectura CPU documentată, verificată prin cod propriu. Nu s-a relansat nicio
imagine proprietară și nu s-a retras verificat niciun patch al kernelului original.
Artefactele istorice de entry sunt păstrate în scopul lor limitat, fără a le
prezenta drept execuție sau boot Sony nou pe executabilul actual.

## 7. Regresia Alpine și storage

Alpine **3.24.4 / Linux 6.18.60-0-virt** pornește pe executabilul nou în toate
cele trei scenarii. Rootul este tmpfs live, iar discul de date VirtIO/FAT32
este separat. Threadurile kernel și cele patru procese user-space au progres
măsurat, preempție și trace pe ambele CPU. Deltele context-switch sunt
**9.899 / 8.840 / 8.477**, iar LOC crește pe ambele vCPU în fiecare caz.

Datele de **1 MiB** persistă după oprire și repornire, cu nonce și hash identice
în guest și la citirea independentă de host:
`4dcf6bf1d11e837bffce7b87337469f67f56d7e0471e441e086577899fc7c836`.
Controlul fără disc este un eșec storage așteptat explicit, nu un succes storage.
Toate trei confirmă shutdown al guestului prin QMP înainte de quit și exit QEMU 0.

## 8. Teste, GPU și graphics

Înainte de modificări au trecut **69 teste Python/qtest**, plus suitele
sintetică, grafică/native și OS. După implementare:

- **75 teste Python/qtest**, fără skip; cele șase noi verifică limitele dovezilor,
  integritatea/path containment, eșecurile de thread și formatul mailbox-ului;
- **12 așteptări sintetice**, plus repetarea aceleiași amprente de fault;
- **4 cazuri MSR** (trei strict reușite și controlul legacy eșuat explicit),
  plus proba A/B inițială pe executabilul păstrat;
- **3 scenarii OS** și persistență verificată;
- **3 cazuri grafice**: framebuffer 640×480 padded, 800×600 și control fără display;
- Vulkan **171 backend / 27 bridge / 22 queue / 22 texture** verificări și proba
  originală, pe RTX 5060 Ti.

Graphics și GPU nu au primit modificări cosmetice sau o nouă animație.
Scanoutul și transfer/readback-ul Vulkan trec automat; fereastra SDL nu a fost
observată fizic din nou. Dovada vizuală a ferestrei rămâne cea din Phase 5.
Nu există compatibilitate GPU PS5 demonstrată.

## 9. Controller

XInput, maparea și diagnosticele sunt păstrate și trec testele offline.
Diagnosticul curent este pasiv, fără interogarea sloturilor. Nu s-a cerut
reconectarea Xbox One S și nu s-a făcut test fizic nou. Captura fizică anterioară
nu conține evenimente primite; inputul fizic și bridge-ul guest rămân neconfirmate.

## 10. Blocaje și limite

Lipsesc specificația SoC și protocoalele/contractele originale enumerate în
matrice. Execuția nouă a imaginilor proprietare rămâne în afara autorizării
fluxului curent. Nu au fost obținute chei, eliminate checks de securitate,
ocolite DRM/encryption/secure boot sau descărcate binare proprietare.

Modul strict nu este un model complet de MSR și nu validează fiecare registru
sau bit rezervat. Nu sunt demonstrate WHPX/KVM, migrarea noii semantici strict,
nested SVM, resetul MSR/SMP sau timing real PS5. Interfețele necunoscute nu sunt
înlocuite cu răspunsuri de succes.

Arhiva completă și hashurile sunt în
evidence/phase7/manifest.json (`evidence/phase7/manifest.json`, excluded local research artifact), iar comparația
în boot-comparison.json (`evidence/phase7/boot-comparison.json`, excluded local research artifact).
Include configurații, argv, timestampuri, loguri CPU/serial/QMP, erorile așteptate,
probele guest și comenzile de build. Imaginile și executabilele nu sunt comise.
Reproducere: [PHASE7_VALIDATION.md](PHASE7_VALIDATION.md).

## 11. Următorul milestone

Extinderea guestului independent la **două vCPU prin INIT/SIPI**, cu GS și
KernelGS distincte per CPU, directed IPI și barrier-controlled SWAPGS/readback.
Un control fără AP sau fără livrare IPI trebuie să eșueze explicit. Păstrarea
regresiei Alpine storage/scheduler verifică efectele asupra unui OS real.
Aceasta închide următorul gol arhitectural măsurabil fără a depinde de o imagine
Sony sau de succes fictiv în serviciile platformei.
