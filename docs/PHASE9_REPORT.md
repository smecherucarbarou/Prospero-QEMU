# Phase 9 — CPL3, tranziții kernel și compatibilitate OS

Raport din 13 noiembrie 2026. Guestul original execută **CPL3 → CPL0 → CPL3
pe ambele vCPU**, prin SYSCALL/SYSRET și INT/IRETQ. Are GDT/TSS/RSP0/IST
per-CPU, memorie user protejată și patru contexte preemptate de timer. Un
defect IRETQ este reprodus în QEMU upstream curat și corectat prin overlay-ul
0004. Aceste rezultate privesc arhitectura x86-64 standard, nu bootul Sony.

## Git și proveniență

Bază: `31dbc61898d82a0e6de3d4933fca9b3f20c7e2f3`, ramură păstrată
`experimental/phase3-boot`. `main` rămâne la
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Commitul nou apare în răspunsul
final și prin `git log -1 --format=%H -- docs/PHASE9_REPORT.md`. Nu se face push.

Toate experimentele noi folosesc cod NASM propriu, loaderul propriu și stubul
AP Phase 8. Regresia OS folosește ISO-ul Alpine oficial existent. Nu au fost
accesate, modificate, decriptate, executate sau reconstruite imagini protejate
de firmware/kernel proprietar. Nu s-a modificat nicio protecție a unui astfel
de sistem. Codul original, commiturile și dovezile fazelor anterioare sunt
păstrate.

QEMU este fixat la v11.0.0,
`98b060da3a4f92b2a994ead5b16a87e783baf77c`. Buildul upstream este un worktree
detached separat, cu surse tracked curate și aceleași opțiuni TCG/SDL/pixman,
fără `prepare_qemu.py` sau overlay-uri.

| Executabil | SHA-256 |
| --- | --- |
| Phase 8 păstrat în `build/phase9-before` | `ca2f6a2a4e634c0b56d0df099f57a0218e064de719dc5aa5eea48ab83d634a68` |
| Upstream curat | `a11aa3aaaee67001d99af049301ad2e39a032bb53fa93e6c005b74c688a562b5` |
| Phase 9 corectat | `1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc` |

Executabilul headless anterior rămâne separat, nemodificat. Manifestul
`evidence/phase9/manifest.json` fixează hashurile surselor, executabilelor și
artefactelor efective. Hashurile sunt ale rulărilor locale, nu o afirmație că
buildurile sunt reproductibile bit-cu-bit pe orice host.

## GDT, TSS, RSP0 și IST

CPU-urile efective sunt APIC/QMP 0 și 3, descoperite prin ACPI cu checksum și
pornite prin INIT/SIPI. Selectorii sunt CS/SS kernel `08/10`, CS/SS user
`23/1b`, TR `28`. Fiecare CPU are GDT și TSS proprii, cu descriptor TSS
verificat din RAM, inclusiv starea busy după LTR. RSP0 este `98000`, respectiv
`78000`. Cele două IST1 au vârfurile `6a000` și `6f000`; IST2 este rezervat
pentru #DF. Nicio dublă excepție nu este acceptată drept succes.

INT 80 și timerul LAPIC selectează RSP0 prin hardware; cadrul comun capturat
începe la RSP0 minus 176. Excepțiile #GP/#PF folosesc efectiv IST1, inclusiv
atunci când stiva user este read-only sau stiva kernel atinge un guard.
Hostul verifică adresa reală a cadrului, vechiul RSP/SS și câmpurile TSS, nu
doar un contor „IST used”. Găurile guard sunt confirmate în PTE-urile capturate.

## SYSCALL/SYSRET, INT și IRETQ

STAR/LSTAR și FMASK sunt inițializate explicit. În primele instrucțiuni după
SYSCALL, înainte de SWAPGS sau schimbarea stivei, guestul înregistrează RSP,
RCX și R11 prin GS user. Astfel este verificat că SYSCALL nu schimbă automat
RSP sau GS. Codul kernel execută SWAPGS, salvează RSP user și selectează
stiva per-CPU. SYSRET restabilește stiva și GS explicit.

Sunt validate selectorii, ținta RCX, R11, păstrarea registrelor, IF/DF/CF
pentru SYSRET și IF/DF pentru INT/IRETQ. FMASK elimină IF/DF/TF/NT/AC la
intrarea kernel. INT verifică și păstrarea valorilor RCX/R11 distincte de cele
folosite la SYSCALL. Returnurile normale sunt limitate de guest la pagina sa
canonică de cod; cazul negativ construiește deliberat un cadru IRETQ invalid.
Recuperarea din excepțiile kernel revine prin IRETQ la cadrul exterior corect.

## Izolare și preempție

CR3 este `180000` pe CPU 0 și `190000` pe CPU 3. Ambele folosesc VA user
`500000`, mapată pe pagini fizice private `500000/501000`. GS user are aceeași
adresă virtuală, dar backing fizic distinct; GS kernel selectează recordul
`61000/62000`. Fiecare CPU are două stive user independente, NX, cu guard.
Codul user comun este read-only. Datele kernel și page tables sunt supervisor.

Fiecare CPU rulează două contexte user. Timerul LAPIC salvează cele 15 GPR-uri
și cadrul IRET în memoria supervisor, selectează celălalt context și revine
în CPL3. Identitatea CPU/task, sentinelele registrelor și progresul RBP sunt
verificate continuu de user. Hostul recitește ambele contexte salvate și
compară fiecare CPU cu trace-ul timerului și CR3-ul său.

Fiecare rulare pozitivă cere minimum **20 de tick-uri și 19 reveniri după
preempție per CPU**, progres în ambele contexte și minimum două apeluri din
fiecare mecanism per context. Ultimul tick parchează CPU-ul în kernel pentru
captură și nu este numărat ca revenire user. Sunt verificate atât MTTCG, cât
și TCG single-thread, cu aceleași imagini guest.

Scrierea CPL3 în contextul kernel al celuilalt CPU este respinsă, iar markerul
rămâne intact. Stivele user ale CPU-ului peer sunt nemapate. Cele două taskuri
de pe același CPU împart CR3: **nu este demonstrată izolare între procese**.
Proba nu este un scheduler complet și nu salvează FPU/SIMD/XSAVE.

## Controale negative și dovezi independente

Fiecare CPU execută **11 excepții deliberate**, adică 22 per rulare:

| Caz | Rezultat cerut |
| --- | --- |
| Citire supervisor din CPL3 | #PF, error 5, CR2 = record propriu |
| CLI din CPL3 | #GP(0), RIP user original |
| INT 81 cu DPL0 | #GP(`40a`), selector de gate IDT |
| Acces date necanonic | #GP(0) |
| Scriere guard user | #PF, error 6, CR2 = guard |
| PUSH pe stivă read-only | #PF, error 7, CR2 = top - 8 |
| Execuție din pagina NX | #PF, error 21, RIP/CR2 = `500000` |
| Scriere în stiva user peer nemapată | #PF, error 6 |
| Țintă IRETQ necanonică | #GP(0) la instrucțiunea IRET, CPL0 |
| PUSH pe guard kernel | #PF, error 2, CPL0 și IST1 efectiv |
| Scriere în contextul kernel peer | #PF, error 7, marker păstrat |

RIP, CS/SS, vechiul RSP, vectorul, error code și adresa cadrului IST sunt
verificate pentru fiecare caz; CR2 este verificat la #PF. Sunt păstrate și
RFLAGS și GS efectiv. Trace-ul QEMU trebuie să confirme excepția pe CR3-ul
CPU-ului respectiv. CR2 vechi la #GP este înregistrat fără a-i atribui sens.

Hostul capturează raw mailbox, paginile user și tabelele de pagini, QMP
registers, trace și codul de ieșire. Cele 50 de verificări trebuie să treacă
împreună. Testele validatorului resping deliberat CPL/CR2/IST fals, stivă
partajată, registru pierdut, preempție absentă, context peer corupt, lipsa
trace-ului CPU, lipsa QMP și cod user făcut writable. Un „PASS” singur nu ajunge.

## Defectul QEMU și A/B

Cu aceiași octeți loader/kernel, atât Phase 8, cât și upstream curat schimbă
CS/CPL și RSP la IRETQ către `0000800000000000`, apoi produc #GP la fetch în
CPL3, cu RIP deja invalid. Ambele CPU reproduc defectul. Guestul îl declară
explicit eșec, cu exit 35; nu este considerat boot sau recuperare reușită.

[AMD APM vol. 3, rev. 3.36, p. 394](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf)
verifică RIP canonic înainte de returnul către privilegiul exterior. În
`helper_ret_protected`, overlay 0004 adaugă verificarea după citirea cadrului
și înainte de încărcarea SS/CS/CPL/RSP/RFLAGS. Un RIP invalid produce #GP(0)
la IRETQ, în CPL0, cu starea originală păstrată. Returnurile valide continuă
să funcționeze. Patchul nu modifică SYSRET și nu relaxează permisiunile.

Aceeași imagine guest trece pe executabilul corectat, cu toate protecțiile
negative intacte. Corecția include calculul canonicalității pentru CR4.LA57,
dar această fază validează runtime doar paging cu patru niveluri/48 biți.
Nu se pretinde validarea completă a tuturor priorităților de excepții sau a
modurilor compatibility/legacy ale IRET.

Au fost corectate separat două greșeli din guest/harness: activarea canalului
qtest înainte de captură și folosirea VA private în timer, în locul adresei
fizice CPU 3. Adăugarea diagnosticului GS a necesitat reîncărcarea indexului
de test după RDMSR. Acestea sunt erori ale probei, reproduse/comparate unde
guestul rula, nu defecte QEMU. Prima versiune a patchului a fost respinsă de
GCC `-Werror=maybe-uninitialized`; versiunea finală păstrează citirea cadrului
în ramura existentă și compilează fără reducerea nivelului de warnings.
Primele loguri de eroare sunt arhivate separat.

## Regresii păstrate

Baseline-ul Phase 8 a fost rulat înainte de modificare. Suita completă finală
include testele originale și noile validatoare:

| Suită | Rezultat |
| --- | --- |
| Python/qtest baseline | 77, fără skip |
| Python/qtest final | 80, fără skip |
| SMP Phase 8 | 6 cazuri: 2 pozitive și 4 controale negative |
| Boot sintetic | 12 scenarii și repeat |
| MSR/canonicalitate | 4 scenarii |
| Alpine | 3 scenarii, scheduling/userspace, VirtIO persistent, shutdown normal |
| Framebuffer | 3 scenarii, inclusiv device absent |
| Vulkan backend/bridge/queue/texture | 171 / 27 / 22 / 22 verificări |
| Privilegii Phase 9 | 2 rulări pozitive, câte 50 verificări host |
| Controller | audit pasiv păstrat, fără polling fizic sau reconectare |

Fixture-ul noilor teste provine dintr-o captură reală, cu hashuri, nu dintr-un
rezultat construit manual. Recorderul recalculează verdictul privilegiilor,
SMP și Alpine din fișierele arhivate și verifică identitatea guestului A/B.

## Limite de platformă și următorul milestone

Nu există dovadă nouă de compatibilitate Sony. Rămân nedemonstrate:

| Dependență | Limită exactă |
| --- | --- |
| Loader și runtime original | Nu avem un contract public complet de cold-entry și runtime validat |
| Inițializare kernel | Handoff, memorie rezervată, metadata și starea per-CPU originală nu sunt verificate |
| Hypervisor | ABI și serviciile platformei nu sunt implementate pe baza unei specificații suficiente |
| Procese de sistem | Serviciile și dependențele de inițializare originale nu rulează |
| Storage/filesystem | VirtIO/FAT/Linux nu implementează controllerele, namespace-urile și filesystem-urile Sony |
| Procesor securizat/mailbox | Protocoalele, efectele și serviciile autentificate nu sunt implementate |
| GPU command processing | Backendul Vulkan de transfer nu execută comenzile, shader-ele sau VM GPU originale |
| Servicii grafice originale | Display/compositor/runtime originale nu sunt prezente sau validate |

Informația proprietară indisponibilă este o limită, nu un motiv de a inventa
servicii sau de a forța succesul. Următorul milestone recomandat este
**preempție cu FPU/SIMD, CR3 per task și TLB shootdown inter-vCPU cu ACK**,
cu negative pentru stare pierdută și mapări stale. Acesta extinde verificabil
compatibilitatea OS folosind exclusiv cod original și sisteme deschise.
NMI/SWAPGS races, CET, signals, LA57 paging și WHPX/KVM rămân teste separate.

Reproducere: [PRIVILEGE.md](PRIVILEGE.md), `scripts/test-phase9.ps1` și
`scripts/record-phase9.py`. Dovezi: `evidence/phase9/manifest.json`.
