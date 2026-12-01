Globe 7.00 — inventarul MSR și contractul CPU observabil, 16 noiembrie 2026

Continuare pe `experimental/phase3-boot`, din HEAD verificat
`abe224964b596f5ceb6e6619f7e50b0786946ff5`. Progresul nou este de analiză:
**banca C0000110–117 este salvată și poate fi restaurată de codul Sony**.
Nu avem încă specificația hardware necesară pentru emularea ei. Am păstrat
QEMU, ELF-ul și captura de execuție existente; nu am pornit o nouă încercare
Sony și nu am rezolvat niciunul dintre cele două tipuri de fault privat.

1. Inventarul și limitele dovezii

ELF-ul original are SHA-256
`8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
Nu are section headers sau simboluri autentificate. Am scanat toți cei
12.910.592 octeți ai PT_LOAD executabil, independent de constantele MSR:
1.541 secvențe brute `0F30/0F32`, dintre care 1.477 situri în decodarea
liniară Capstone și 64 coincidențe în interiorul altor instrucțiuni/date.
Fiecare candidat brut are o clasificare în inventar.

Propagarea conservatoare urmărește aliasuri de registre, valori finite,
aritmetică, adrese RIP-relative, citiri din tabele read-only fără relocări,
reunirea ramurilor și argumente ale apelurilor directe către helperi.
Apelurile invalidează registrele volatile; rezultatul RDMSR rămâne necunoscut.
Nu tratez inițializatorii RW sau destinațiile RELA ca valori runtime constante.
Cele 137 de regiuni sunt deduse din prologuri, ținte CALL și intrări assembly
verificate anterior; ele nu sunt nume de funcții Sony recuperate.

La 1.441 situri există un index constant sau o mulțime finită posibilă.
La 36, indexul rămâne dependent de argumente, memorie, bucle sau control flow
indirect. Toate cele 36 au fost inspectate separat și au formule în
`unresolved-index-review.json`. Ele includ helperi generici cu `ECX=EDI`,
MTRR, MCA, P-state și registre de performanță indexate. Un helper cu argument
arbitrar poate accesa și banca privată; nu îl excludem din analiză.
Sunt păstrate și cele 10 apeluri directe candidate către regiuni cu astfel
de accesări, inclusiv rezultatele și limitele instanțierii argumentelor.

Acesta este un inventar exhaustiv al candidaților opcode din segment și o
analiză explicit limitată a fluxului de date. Nu este o demonstrație a tuturor
căilor executabile dintr-un binar x86 fără simboluri. Salturile indirecte,
apelurile indirecte, stack spills și tabelele runtime rămân limite vizibile;
nu afirmăm absența absolută a altor accesări sau a unui disable indirect.

Pentru toate cele 545 situri relevante cunoscute și cele 36 cu index
necunoscut am confruntat independent granițele, opcode-urile și mnemonicele
cu GNU objdump: **581 situri concordante**. Contextele înainte/după, producătorii
registrelor, ramurile, indecșii, valorile scrise și consumatorii apropiați sunt
în `msr-inventory.json.gz`; lista ușor de filtrat este `msr-sites.csv`.

| MSR | RDMSR identificate | WRMSR identificate | Utilizare stabilită static |
| --- | ---: | ---: | --- |
| C000010F | 0 | 2 | Scrierea valorii 1 în CPU init și trap 10 |
| Fiecare C0000110…117 | 48 | 3 | Save în frame și restaurare condiționată |
| 1D9 | 0 | 5 | Scrierea valorii 1, inclusiv după CPU init și la rearmare |
| 1DB / 1DC | 1 / 1 | 0 / 0 | Captură last-branch în traseul trap 10 |
| 1DD / 1DE | 64 / 64 | 0 / 0 | 48 secvențe extinse; alte căi de diagnostic/logging |

Numerele sunt situri statice distincte, nu instrucțiuni executate. Pentru
indexuri dinamice, absența din acest tabel nu dovedește imposibilitatea accesului.

2. Intenția scrierii `C000010F=1`

Rutina de la `FFFFFFFF80A19C30` configurează CR4, NX/EFER și tratează anumite
familii AMD și caracteristici VIA. Toate căile normale converg în:

```text
FFFFFFFF80A19E03  mov eax,1
FFFFFFFF80A19E08  xor edx,edx
FFFFFFFF80A19E0A  mov ecx,0xC000010F
FFFFFFFF80A19E0F  wrmsr
FFFFFFFF80A19E11  pop rbx
FFFFFFFF80A19E12  pop rbp
FFFFFFFF80A19E13  ret
```

Parcurgerea CFG fără WRMSR nu găsește nicio revenire normală. Scrierea privată
nu este protejată de verificarea vendorului, familiei, bitului hypervisor sau
a unei capabilități CPUID în această funcție. Ramura VIA conține CPUID, dar
nici ea nu evită coada. Nu există un flag de configurare între cei trei
producători și WRMSR. Prin urmare, simpla schimbare a identității EPYC nu oferă
o ramură care să evite legitim această instrucțiune.

În captura originală, rutina nu execută niciun CPUID inline. Ea citește
rezultatele deja stocate de identificarea CPU. Valorile, cu producătorii Sony
verificați în aceeași captură, includ:

| Global / consumator | Valoare observată | Producător original |
| --- | --- | --- |
| `84445F30`, SSE/FXSR | `078BFBFD` | `80B2F421` |
| `84445EF0`, caracteristici standard extinse după politica kernelului | `0` | `80B2F74B` |
| octet `84445EEA`, test NX | `50` | dword scris la `80B2F7BE` |
| `84445F38`, vendor numeric | `1022` | `80B2F6C9` |
| `84445F40`, semnătură | `00800F12` | `80B2F415` |

Familia rezultată este 17h. Workaround-urile pentru 10h/12h sunt sărite;
scrierea privată este tot atinsă. Citirea originală EFER și scrierea cu NX
au avut loc înaintea ei. Acest flux este stabilit din opcodes și RSP,
nu dintr-un șir artificial de identificare Sony.

Al doilea sit este `FFFFFFFF80628D67`. Tabela originală de salturi și testul
de la `80628D27` confirmă trap software **10**. Codul citește `1DB` la
`80628D32` și `1DC` la `80628D49`, combină EDX:EAX și salvează perechea la
`[R14+588]` / `[R14+590]`, unde R14 vine din `gs:[0]`. Apoi scrie
`C000010F=1` și `1D9=1` la `80628D75`. Repetarea valorii 1 lângă legacy LBR
susține ipoteza rearmării unui mecanism de debug. Nu stabilește efectul bitului
0 și nici nu dovedește că cele opt registre sunt activate de el.

Rutina CPU init are patru apelanți direcți identificați: `805D1CAA`,
`809F1333`, `809F1F37`, `80BC9B33`. Ultimul este cel executat în bootstrap.
Nu am demonstrat un apel direct al acestei rutine din panică. Celălalt WRMSR
este în funcția de dispatch al trapurilor, pe ramura specifică trap 10.
În setul rezolvat nu există RDMSR C000010F, scriere a altei valori sau disable;
helperii indirecți împiedică transformarea observației într-o afirmație absolută.

3. Banca `C0000110–117`: save, syscall și restore

Am verificat 48 secvențe complete. Fiecare citește `1DD`, `1DE`, apoi cele
opt registre în ordine, fără verificare CPUID între aceste citiri. Pentru
handlerul #GP executat, maparea este:

| MSR | RIP RDMSR | Slot frame | WRMSR restore SYSRET | WRMSR restore IRET | WRMSR restore syscall |
| --- | --- | --- | --- | --- | --- |
| C0000110 | `80452014` | `A0` | `8045236C` | `804552EF` | `804558C1` |
| C0000111 | `8045202F` | `A8` | `80452387` | `8045530A` | `804558DC` |
| C0000112 | `8045204A` | `B0` | `804523A2` | `80455325` | `804558F7` |
| C0000113 | `80452065` | `B8` | `804523BD` | `80455340` | `80455912` |
| C0000114 | `80452080` | `C0` | `804523D8` | `8045535B` | `8045592D` |
| C0000115 | `8045209B` | `C8` | `804523F3` | `80455376` | `80455948` |
| C0000116 | `804520B6` | `D0` | `8045240E` | `80455391` | `80455963` |
| C0000117 | `804520D1` | `D8` | `80452429` | `804553AC` | `8045597E` |

Adresele scurte din tabele au prefixul `FFFFFFFF`. Toate cele 384 RDMSR și
24 WRMSR au RIP complet în inventar. `1DD/1DE` ajung separat în sloturile
`90/98`. Traseul syscall de la `80455630` citește și el banca, începând la
`804556E2`; utilizarea statică depășește tratarea faulturilor. Acest syscall
nu a fost executat în experiment.

Cele trei restore-uri testează `dword [rsp+88] & 8` la `80452342`,
`804552C5`, respectiv `80455897`. Dacă bitul este zero, JE sare peste toate
cele opt WRMSR. Dacă este setat, fiecare valoare de 64 biți este încărcată din
slotul său, copiată în RDX, deplasată cu 32 și trimisă ca EDX:EAX. Acestea sunt
restaurări ale cadrului, nu inițializări cu zero și nici un layout de câmpuri MSR.

În plus, `FFFFFFFF8062A960` execută:

```text
mov rax,[rdi+0x460]
or dword [rax+0x88],8
```

`+460` este pointerul de frame al threadului folosit și de dispatch-ul original.
Doi apelanți direcți, `80D3D31D` și `80D3D761`, activează calea când bitul 3
din octetul de proces `+B1` este setat. Numele exact al flagului privat nu a fost
recuperat. Aceasta dovedește existența unei căi software care cere restaurarea;
nu dovedește că acele WRMSR ar reuși pe hardware și nici că au fost executate aici.

Nu am găsit o inițializare constantă separată a băncii în siturile rezolvate.
Nu putem atribui perechi from/to, reset, măști de scriere, ordine cronologică,
freeze sau actualizare automată la excepții. Copierea în frame este observabilă;
interpretarea hardware rămâne necunoscută. Relația cauzală cu C000010F rămâne
o ipoteză, chiar dacă utilizările sunt coerente cu un subsistem de debug.

4. Profilul CPU și sursele publice

Configurația capturii Sony este exact
`EPYC,x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on,x-ps5lab-amd-lbr=on`, TCG
single-thread cu `one-insn-per-tb=on`, un vCPU și 512 MiB. SHA-256 QEMU testat:
`74e81e81dab8edcdf034dc2e69445b34eff825e7ab9b85c4642664a00a88a9f0`.
Am păstrat separat argv-ul probei CPUID și argv-ul încercării Sony.

Identitatea măsurată este `AuthenticAMD`, familia 17h, model 01h, stepping 2,
max basic Dh, max extins 8000001Eh. Codul pinned QEMU definește exact aceste
valori pentru EPYC. Cele **9** CPUID-uri Sony sunt extrase individual din trace
și comparate cu proba de 1.184 înregistrări:

| Input EAX | EAX | EBX | ECX | EDX |
| --- | --- | --- | --- | --- |
| 0 | 0000000D | 68747541 | 444D4163 | 69746E65 |
| 1 | 00800F12 | 00000800 | F6D8320B | 078BFBFD |
| 40000000 | 40000001 | 54474354 | 43544743 | 47435447 |
| 5 | 00000000 | 00000000 | 00000003 | 00000000 |
| 7, ECX=0 | 00000000 | 209C01A9 | 00000000 | 00000000 |
| 80000000 | 8000001E | 68747541 | 444D4163 | 69746E65 |
| 80000001 | 00800F12 | 00000000 | 00000175 | 2DD3FBFD |
| 80000007 | 00000000 | 00000000 | 00000000 | 00000000 |
| 80000008 | 00003028 | 00000000 | 00000000 | 00000000 |

Bitul hypervisor este prezent, CR4 la aceste interogări este 20h și OSXSAVE
nu este activ. DE/MSR și mecanismele standard nu constituie o promisiune că
există banca privată. Șase avertismente TCG arată feature-uri cerute de model,
dar filtrate: fxsr-opt, misalignsse, osvw, topoext, nrip-save și xsavec.
Nu am activat niciunul și nu folosim modelul nominal ca dovadă de implementare.

Răspunsul brut EAX=7 pentru inputul 80000022 este în afara maximului extins.
Sursa pinned QEMU redirecționează indexurile nevalide către maximul basic Dh;
acei biți nu anunță LBR Stack. Kernelul Sony nu a interogat această frunză
în execuția verificată. Rezultatul nu este cauza selecției unei căi LBR moderne.

Documentația AMD APM 24593 rev.3.39 descrie LBR Stack cu bitul **6** din
C000010F și detectare prin CPUID 80000022:EAX[1]. Linux v6.10 folosește aceeași
definiție și banca de recorduri `C0010300+2*i`, distinctă de `C0000110–117`.
BRS din Linux este alt mecanism, pentru Family19h, cu bitul 2 și condiții proprii.
Niciunul nu definește valoarea Sony 1. Nu transferăm o definiție modernă peste
bitul 0 al siliciului Sony. [AMD APM, documentul producătorului](https://www.cs.wm.edu/~smherwig/readings/manuals/amd/sdm/amd64_arch_programmers_manual-vol2-system_programming.pdf),
[Linux LBR](https://github.com/torvalds/linux/blob/v6.10/arch/x86/events/amd/lbr.c),
[Linux BRS](https://github.com/torvalds/linux/blob/v6.10/arch/x86/events/amd/brs.c).

PPR 54945 documentează legacy LBR pentru EPYC-ul selectat. FreeBSD 11 are
aceleași workaround-uri 10h/12h și verificări hypervisor ca structura observată,
dar fără coada privată Sony în funcția de inițializare. FreeBSD frame.h definește
biții publici 1/2/4, fără să ofere numele/semantica bitului privat 8.
[FreeBSD initcpu](https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/amd64/amd64/initcpu.c),
[FreeBSD frame](https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/x86/include/frame.h).

Am reverificat hash-urile celor două manuale locale și am păstrat hash-uri și
referințe de linii pentru sursele publice Linux/FreeBSD, QEMU pinned și patchul
public ps5-linux `14728289cc8a06a1d5ba40be82879695a88b00fc`. Ultimul nu conține
definițiile private căutate. Lipsa unei definiții în acest corpus nu dovedește
absența ei din hardware. Nu am obținut documentație privată sau o captură hardware.

EPYC-Rome este o alternativă justificată pentru comparație de generație:
familia 17h/model31h/stepping0 în QEMU, mai apropiată de descrierea publică
Zen2 a PS5 retail. Specificația retail nu identifică CPUID-ul acestui devkit.
Probele proprii istorice EPYC și EPYC-Rome strict au produs aceleași faulturi
private. Nici profilul Rome, nici un profil modern care anunță bitul 6 nu
introduc în TCG semantica băncii Sony. Nu am schimbat profilul și nu am rulat
un kernel Sony alternativ. [Specificația Sony](https://blog.playstation.com/2020/03/18/unveiling-new-details-of-playstation-5-hardware-technical-specs/).

Concluzia auditului: identitatea și rezultatele observate sunt coerente cu
modelul generic EPYC și cu filtrarea TCG; **compatibilitatea completă cu
așteptările Sony nu este demonstrată și cele două accesări private eșuează**.
Nu am găsit un feature AMD public pe care să îl expunem legitim pentru a le
rezolva. Contractul privat necunoscut este explicația de lucru mai bine susținută;
prerechizitele boot/hypervisor ale hardware-ului autentic rămân o necunoscută
separată. Schimbarea numelui CPU nu este o rezolvare arhitecturală.

5. Ipoteze, implementare și pragul următor

`hypotheses.json` conține pentru fiecare ipoteză suport, contradicții,
informații lipsă, experiment minim, rezultat așteptat și criteriu de respingere.

| Ipoteză | Evaluare | Experiment care o discriminează |
| --- | --- | --- |
| Lipsește doar legacy LBR documentat | Insuficientă, respinsă de captura existentă | Reverificarea mailbox-urilor și a celor două citiri native reușite |
| Profilul Rome rezolvă singur contractul | Slab susținută | Sursele modelelor, CFG și probele strict deja capturate |
| Extensie AMD/Sony privată de debug | Ipoteza principală; legătura bit0–bancă nedovedită | Captură autorizată înainte/după scrierea nativă și evenimente cunoscute |
| Lipsește o prerechizită de boot/mod CPU | Deschisă | Compararea stării autentice pre-entry cu handoff-ul măsurat |
| Bit0 trebuie reinterpretat ca bit6 modern | Implementare nejustificată | Comparația valorilor originale, băncilor și CPUID respinge substituția |
| Banca este read-only și zero | Model nejustificat | Cele trei restore-uri și setterul real contrazic contractul software propus |

Am implementat analizorul conservator, inventarul, extragerea CPUID original,
verificarea independentă a siturilor și 15 teste cu mici programe x86 proprii.
Testele verifică propagare prin registre și ramuri, argumente de helper,
call clobbers, tabele, relocări, scrieri parțiale, indecși ECX de 32 biți,
shift counts și convergența buclelor. Ele au identificat și permis corectarea
unei erori de decodare la capătul unui buffer în noul analizor.

Nu am adăugat patch QEMU: nu putem încă defini corect resetul, măștile sau
efectele hardware. Patchul 0005 rămâne opt-in și limitat: BTF nesuportat,
SMM/SVM/task switches și unele transferuri fără validare completă, INIT fără
validare completă LBR. Nu am lărgit suportul CPUID sau allowlist-ul MSR.
Nu există o nouă captură bounded justificată și nici sensitivity run synthetic.

Pasul concret este obținerea datelor specificate în
`hardware-requirements.json`: identitate/microcod/mod, permisiuni de acces,
valori pre-init, efectul scrierii originale 1, tranziții după branch/interrupt/
exception/debug, restaurarea condiționată și domeniul per-thread/reset.
Datele trebuie să provină din hardware relevant autorizat sau din documentație
publică specifică. Nu cerem chei, surse private, extracții neautorizate ori bypass.
O simplă captură de valori citite nu stabilește măștile de scriere.

Abia după stabilirea acestor reguli este justificată o implementare separată,
opt-in, per-vCPU, cu reset/migrare și probe pozitive/negative; apoi se poate
reconstrui QEMU într-un director separat și relua runnerul bounded existent.
Acesta este pragul imediat înainte de continuarea inițializării către primul
proces Sony. Cele 14.970 relocări externe și regiunea disputată rămân nemapate.

6. Execuție, teste, conservare și reproducere

Reverificarea offline confruntă opcode-urile și starea arhitecturală cu RSP-ul
brut deja capturat. Reconfirmă 21 history checks LBR, 92 operații diagnostice,
reset/migrare și cele 1.184 înregistrări CPUID. Numărătorile Sony rămân:

| Categorie | Instrucțiuni originale retrase și verificate |
| --- | ---: |
| Inițializare | 15.806 |
| Primul handler #GP | 18 |
| Handler #GP imbricat | 18 |
| Total | **15.842** |
| Instrucțiuni Sony noi în această etapă | **0** |

Cele trei instrucțiuni care au faultat și cele opt evenimente REP parțiale
sunt excluse. Faulturile rămân WRMSR `80A19E0F` și RDMSR `80452014`, inclusiv
repetarea acestuia în handlerul imbricat. Inițializarea principală
`FFFFFFFF80BC9030` nu a revenit; nicio rutină nativă suplimentară nu a fost
încheiată și nu există proces Sony, SceSysCore sau VSH.

**211 teste Python trecute, fără skip**, inclusiv cele 15 teste noi;
`tests.log` păstrează rezultatul. Suitele QEMU ale testelor folosesc probe
proprii; nu constituie o nouă rulare a kernelului Sony. Manifestul și
`preservation.json` verifică fișierele originale, dovezile vechi față de Git,
sursele QEMU și executabilele existente. `main` rămâne
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Nu există push.

Reproducere de analiză și teste, fără lansare Sony:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/collect-globe-cpu-sources.py        # verifică sursele cache
# Pentru recuperarea textelor publice lipsă: același script cu --fetch
python scripts/inventory-globe-msrs.py
python scripts/analyze-globe-private-contract.py
$env:PS5LAB_QEMU='build/globe-lbr\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts/record-globe-cpu-contract.py
```

Livrabilele sunt în `evidence/globe700-cpu-contract`: inventar gzip/CSV,
contextele assembly, `private-contract.json`, `cpu-profile-audit.json`,
`unresolved-index-review.json`, ipoteze, cerințe hardware, surse, verificarea
baseline-ului, teste și manifest. Commitul local final este identificabil prin
`git log -1 --format='%H %s' -- docs/GLOBE_700_PRIVATE_CPU_CONTRACT.md`.
