# Phase 13 — contractul autentic de intrare nu este stabilit

**Alegerea susținută de dovezi este B:** captura actuală nu furnizează suficientă
stare verificată pentru inițializare Sony autentică independentă. Recomandarea
este oprirea acestei căi de cold boot până la obținerea unui contract original
și a datelor inițiale corespunzătoare, sau a unui checkpoint coerent cu o
interfață de resume documentată. Nu recomand înlocuirea GS, resetarea datelor
live ori mutarea la alt entry pentru a obține mai multe instrucțiuni.

Acest rezultat nu afirmă imposibilitatea oricărui experiment viitor. Separă
reproducerea celor 105 instrucțiuni originale de inițializarea autentică.
Nu a fost justificată sau efectuată o nouă execuție Sony în Phase 13.

Lucrat la 15 noiembrie 2026 în `<repo>`, pe `experimental/phase3-boot`, pornind
din `af858a4a7203d6506eea2860b01eb86892783903`. Commitul rezultat este indicat
în răspunsul final și prin `git log -1 --format=%H -- docs/PHASE13_REPORT.md`.

## 1. Natura capturii și proveniența afirmațiilor

Captura are 103.546.880 bytes și SHA-256
`c3f745e25dc25ee7afef89eb418b295b6334bbefe8aa17e6886483c35d78cddd`.
Hashurile secțiunilor text și data au fost recalculate și corespund exact
metadatelor. Integritatea fișierului este verificată; nu este o autentificare
de semnătură Sony sau o validare independentă a procesului de captură.

README-ul și JSON-ul sursei declară **flat live RAM reconstruction**, capturată
la 13 octombrie 2026, cu text și date din același boot. Repository-ul local
al capturii, la `eb8ab03faa5d18c15f09f4b407c71e2aeeedf4b9`, are un singur commit
și trei fișiere urmărite: README, JSON și arhiva gzip. Fișierul raw existent
decomprimat este necomis în acel repository și corespunde hashului autorizat.
Inventarul nu identifică un export CPU/MSR, un manifest de loader original,
tabele fizice originale ori un checkpoint de dispozitive.

| Componentă | Ce confirmă | Ce nu confirmă |
| --- | --- | --- |
| Text: 13.369.344 bytes, VA `ffffffff9e3f0000` | octeții și codul analizat | că datele și platforma sunt în starea de cold boot |
| Data: 90.177.536 bytes, VA `ffffffff9f0b0000` | un interval virtual live capturat | maparea fizică originală și completitudinea heap/thread/per-CPU |
| Fișier raw | două secțiuni contigue, hashuri corecte | un ELF sau un container cu entry/segmente de încărcare originale |
| Metadate | 688 pagini indisponibile, reprezentate prin zero | conținutul lor, bitmap complet de validitate și baza explicită a indicilor |
| Capturi Phase 12 | starea QEMU experimentală | starea CPU originală a consolei |

Există **12.073 pagini de date integral zero**, la unitatea de analiză de 4 KiB.
Nu le clasificăm automat ca lipsă sau BSS. Metadatele declară numai 688 pagini
indisponibile; zero-urile valide și paddingul nu pot fi separate prin conținut.

Metadatele nu spun explicit dacă `start_page=21328`, `end_page=22016` sunt
relative la întregul fișier sau la secțiunea data. Unitatea de 4 KiB este
dedusă din dimensiunea data / indicele final, nu o afirmație despre granulația
paginilor kernel Sony. Ambele interpretări sunt compatibile cu octeții zero:

| Interpretare | Interval de offseturi, capăt exclusiv |
| --- | --- |
| relativ la imagine | `05350000..05600000` |
| relativ la data | `06010000..062c0000` |

La această unitate, fiecare candidat are 2.818.048 bytes. **Nu există dovadă
suficientă pentru a selecta automat unul.** Niciun interval nu este reparat,
completat sau introdus într-o mapare originală inventată.

## 2. Ce fel de entry există în text

Au fost disasamblate read-only trei ferestre din captura verificată. Ferestrele,
hashurile și disasamblarea sunt în `bootstrap-contract.json`. Niciuna dintre
aceste funcții nu a fost executată din nou în această fază.

`ffffffff9e642a90` este un **candidat de inițializare** susținut de cod și de
execuția anterioară: scrie BDA `472`, forțează RFLAGS=2, salvează vechiul RSP,
schimbă stiva la `ffffffffa1131000`, citește două dword-uri la vechiul RSP+4/+8
și apelează `ffffffff9edf8790`. După întoarcere, codul ar folosi RAX ca RSP și
ar apela `ffffffff9e9261f0`. Partea de după primul apel nu a fost atinsă.

Acesta nu este un entry autonom care poate crea orice stare lipsă. Presupune
deja long mode, privilegii, mapări, stive, date și inputuri coerente. Execuția
actuală dovedește că adresa poate primi control și executa cod original,
**nu că această instanță live a datelor este independent bootabilă**.

`ffffffff9e3f0010` este un candidat wakeup: încarcă un GDT din globale capturate
și apelează `ffffffff9e6428f0`. Acesta din urmă restaurează CR3, segmente,
baze FS/GS/KernelGS și alte registre prin citiri dintr-un argument RDI, apoi
revine spre o adresă salvată. Eticheta de resume este o inferență susținută de
instrucțiuni și de documentația referinței, nu un nou contract Sony certificat.

Această alternativă are o lipsă concretă: codul wakeup încarcă RDI din
`ffffffffa188f120`; qword-ul este **`ffff8e7701c11600`**, în afara secțiunilor
virtuale capturate. Opcode-urile de restaurare citesc până la offsetul `143`
inclusiv din acel argument; obiectul necesar nu este disponibil în intervalele
descrise de captură. Nu îi atribuim un layout C și nu fabricăm un înlocuitor.

Există și informație parțială: operandul inițial CR3 citit din
`ffffffffa1f37e60` are valoarea `22244000`; descriptorul GDT salvat în globale
are limita `67` și baza `ffffffffa1fa55e0`, cu bytes în captură. Acestea sunt
**valori din memorie**, nu un checkpoint CPU sincronizat. Valoarea CR3 singură
nu identifică paginile fizice originale într-un fișier de intervale virtuale.
Nu justifică o încercare de resume.

## 3. Stare confirmată, cerințe observabile și necunoscute

Valorile următoare sunt observate în guestul QEMU Phase 12, recalculat offline.
Numerele exacte nu sunt prezentate ca cerințe obligatorii ale loaderului Sony.

| Element | Confirmat / dedus din cod | Ce rămâne necunoscut |
| --- | --- | --- |
| GS / KernelGS / FS | toate bazele zero; selector GS `10`; citirea GS:[0] produce pointerul BIOS | bazele și contextul original la entry; dacă un cold path corect ar evita acest consumator |
| CR0 / CR3 / CR4 / EFER | `80010011 / 80000 / 20 / 500`; long mode activ | valorile și rădăcinile originale, CPUID și MSR/platform state complet |
| Segmente | CS `8`, SS/DS/ES/FS/GS `10`; CS64, CPL0 | numerele/descriptori originali; nu deducem o cerință din alegerea laboratorului |
| Paging | identity, KVA și DMAP construite de loader; walk fizic verificat | maparea originală a capturii și backing-ul adreselor externe |
| Stiva loader | RSP `98000`; cuvinte `[0,246b0,246b1]` | stiva originală și manifestul parametrilor ei |
| Stiva temporară kernel | LEA din cod la `ffffffffa1131000`; mapare writable și utilizare observate | conținutul și contextul CPU original asociat capturii |
| Registre entry | toate GPR și RFLAGS din Phase 12; RAX=entry; codul citește vechiul RSP+4/+8 | un ABI autentic pentru toate registrele; RDI la resume nu este RDI-ul arbitrar de cold entry |
| Per-CPU/thread | qword-uri live cu ținte externe; consumator GS înaintea inițializării GS ulterioare | obiectele complete, relațiile și starea lor autentică înainte de entry |
| Parametri low-memory | citiri originale la `9bf4c`, `9bf54`, `9b6f4`; zero în experiment | valorile consolei și formatul complet, pentru acest input/build |
| Preload metadata | loaderul independent golește o pagină după captura relocată | metadata originală, memmap, module/env și proveniența lor |
| Excepții/întreruperi | IDT bootstrap `base=0, limit=3ff`; #GP→#DF→triple fault | starea originală IDT/TSS/IRQ/platform; kernelul nu ajunge să-și instaleze contextul |

GS_BASE zero este valid arhitectural. Eșecul software este relația dintre această
stare, ramura aleasă de datele live și consumatorul întâlnit. Nu este demonstrată
cerința universală „orice entry Sony trebuie să primească GS nonzero”.

Globalul `ffffffffa199b098` conține `ffff8e775ff65780` și selectează ramura
nenulă care ajunge la consumatorul GS. Primul qword la `ffffffffa1fb8f00`
conține `ffff8e7745201a40`, tot în afara intervalelor capturate. Pentru această
a doua țintă există o citire QEMU Phase 12 cu zero. Nu confundăm maparea proaspătă
a laboratorului cu backing-ul consolei originale și nu declarăm că toate
structurile kernel sunt identificate doar din aceste două valori.

## 4. Comparația loaderelor și limita referinței

Referința R0nov4 și logurile au fost inspectate read-only, la commitul existent
`429fe62d1f611f09a925354ab17f5ef65e1786bd`. Hashurile fișierelor și modificările
locale preexistente sunt păstrate. Niciun script sau loader de referință nu rulează.

| Categorie | Loader independent actual | Referință experimentală | Valoare ca probă autentică |
| --- | --- | --- | --- |
| x86-64 standard | GDT, PAE/LME/PG, segmente și stive | aceleași mecanisme generale | demonstrează mecanisme CPU, nu ABI proprietar |
| Handoff specific | copie integrală 103 MB, mapări de laborator, params/metadata goale | altă imagine, 65.224.704 bytes, parametri și metadata create | inputurile și presupunerile diferă |
| Interpretare stack | două page numbers alese după dimensiunea capturii | modulep/physfree din reverse engineering | citirile și shifturile sunt verificabile; valorile originale nu sunt documentate de loaderul Sony |
| GS/per-CPU | nu inventează obiecte | construiește scratch pcpu, thread/proc și self pointer | aceste valori artificiale nu stabilesc contractul original |
| Integritate/comportament | zero instrucțiuni Sony modificate | patch table 676, inclusiv CFI; substituții hypercall și modificări de comportament | referința nu este un control autentic fără modificări |
| Platformă/IRQ | PC/EPYC, faulturi păstrate | ipoteze și ajustări ale experimentului, inclusiv semnături ACPI alterate | nu dovedește starea platformei PS5 |

Diferență concretă importantă: pentru loaderul actual, captura relocată ocupă
PA `1e3f0000..246b0000`, iar modulep este `246b0000`. Metadata referinței la
`22224000` ar cădea **în interiorul capturii actuale relocate**. Transferarea
literală a acelei plasări ar suprascrie datele actuale. Validatorul o raportează;
nu efectuează transferul și nu propune o altă adresă „autentică”.

Documentele vechi ale referinței numesc RSP+4/+8 boothowto/bootdev; documentele
ulterioare își corectează etichetele la modulep/physfree. Prioritatea este dată
instrucțiunilor și observațiilor, iar semantica referinței este etichetată drept
reverse engineering, nu documentație originală de loader.

## 5. Strategia A versus B și următorul prerechizit

**A, în forma limitată, este demonstrată:** avem autorizare legată de hash,
text/data identificabile, entry atins și 105 instrucțiuni originale reproductibile
pe custom/upstream. Acestea justifică cercetarea read-only și reproducerea
frontierei când se schimbă o ipoteză relevantă.

**A pentru inițializare autentică nu este susținută:** nu există ABI original,
stare cold inițială, validitate completă a memoriei sau checkpoint CPU/memorie/
platformă coerent. Un register dump QEMU și canonicalitatea unui pointer nu
completează aceste lipsuri. Repetarea identică a rulării nu ar testa o ipoteză nouă.

**B este recomandarea pentru artefactele existente.** Următorul input util trebuie
să aleagă explicit unul dintre modelele următoare, pentru exact același build:

- **Cold entry:** documentație originală/verificabilă a ABI-ului și stării pre-entry,
  împreună cu imaginea inițială/data/BSS adecvată, metadata și harta memoriei.
  Valorile corecte nu se deduc prin curățarea arbitrară a capturii live.
- **Resume/checkpoint:** o interfață documentată și permisă, un punct coerent de
  oprire, contexte CPU pentru nucleele relevante, descriptorii/MSR, page tables,
  backing-ul obiectelor/stivelor necesare și starea platformei. Valoarea unui
  pointer salvat nu substituie obiectul indicat sau sincronizarea checkpointului.

În ambele cazuri sunt necesare proveniență, identitatea buildului, hashuri,
semantica exactă a paginilor disponibile/lipsă și dreptul de utilizare al fiecărui
artefact. Acesta este un criteriu de acceptare a dovezii; nu o instrucțiune de
extragere de chei, decriptare sau ocolire a protecțiilor.

### Disponibilitate prin interfețe documentate

Au fost consultate doar surse publice primare:

- [Backup PS5](https://www.playstation.com/en-us/support/hardware/back-up-ps5-data-USB/)
  documentează jocuri/aplicații, salvări, capturi media și setări. Nu descrie un
  export de context CPU/MSR sau un checkpoint kernel; nu îl tratăm ca sursă a lor.
- [Actualizare PS5](https://www.playstation.com/en-us/support/hardware/ps5/system-software/)
  documentează instalarea PUP pe consolă. Nu documentează transformarea sa într-un
  input raw pentru QEMU. Nu s-a făcut update, reinstalare sau decriptare.
- [Resurse PlayStation Partners](https://sonyinteractive.com/en/news/blog/showing-your-game-to-playstation/)
  sunt disponibile după aprobare și acordul corespunzător. Acesta este un canal
  oficial de documentație/suport; pagina publică **nu promite** acces la un export
  privilegiat de kernel 13.60, un contract de boot sau permisiunea acestui experiment.

Nu am identificat în sursele consultate o interfață publică documentată care să
livreze starea lipsă necesară aici. Nu afirm că nicio interfață autorizată nu poate
exista. Următorul pas este obținerea documentației/artefactelor de la furnizorul
capturii prin mecanismul său deja autorizat, dacă acel mecanism documentează și
permite exporturile necesare, sau prin suport oficial potrivit. Nu există în
workspace documentația unei astfel de interfețe complete și nu a fost contactat nimeni.

## 6. Rezultatul practic și verificarea independentă

`ps5lab/bootstrap_contract.py` și `scripts/audit-bootstrap-contract.py` implementează
un auditor offline, specific capturii autorizate. Nu importă un contract „așteptat”
dintr-o presupunere și nu oferă opțiuni de repair, execute sau force-ready.

Auditorul:

1. verifică dimensiunea/hashul integral, limitele și hashurile secțiunilor;
2. verifică numărul paginilor indisponibile și păstrează ambiguitatea indicilor;
3. fixează manifestul Phase 12 la hashul din commitul de pornire și verifică
   **418 fișiere** arhivate;
4. compară registrele logului pasiv cu istoria normalizată, instrucțiunile cu
   captura, tabelele fizice și accesibilitatea stivelor/parametrilor;
5. verifică long mode și mapările writable necesare acceselor observate;
6. compară custom/upstream, inventariază dependențele de resume și diferențele
   loaderelor, fără a transforma datele lipsă în valori implicite;
7. emite JSON cu dovezi, clase de certitudine, lipsuri și decizia B.

```powershell
# Recalculare offline. Exit 0 = audit valid, nu boot pregătit.
.\scripts\audit-bootstrap-contract.ps1

# Gate de pregătire: exit 3 pentru captura actuală, fără execuție Sony.
.\scripts\audit-bootstrap-contract.ps1 -RequireAuthenticReady

# Fișierele de intrare rămân read-only; raport nou în directorul Phase 13.
python scripts\audit-bootstrap-contract.py --output evidence/phase13/bootstrap-contract.json
```

Exit 2 înseamnă eroare de integritate/schema/input. Exit 3 separă auditul trecut
de lipsa pregătirii autentice; nu este un eșec ascuns și nu există flag de ocolire.
Rezultatul este determinist pentru aceleași inputuri. Un label „cold boot”, un
entry adăugat în JSON sau un flag `passed` nu certifică autenticitatea.

## 7. Validare și limita milestone-ului

Suită Python/qtest rulată în această fază: **97 teste, fără skip**, inclusiv toate
cele 91 existente și șase teste ale noului auditor. Controalele negative acoperă
hashuri, secțiuni suprapuse, indexare ambiguă, intervale declarate contradictorii,
acces virtual fără backing, manifest modificat, path escape și flaguri de succes
fără octeții reali ai instrucțiunilor. CLI-ul normal și gate-ul cu exit 3 sunt
exercitate; două recalculări produc rapoarte identice.

Regresiile Alpine/SMP/CPL3/framebuffer/Vulkan din Phase 12 sunt revalidate ca
dovezi prin manifest, **nu relansate în Phase 13**. QEMU, guesturile și loaderul
de execuție nu au fost modificate; adăugirile sunt strict offline. Valorile
171/27/22/22 rămân rezultate Phase 12, nu benchmarkuri noi ale acestei faze.

Originalele, checkout-urile de referință și captură, loaderul și hashurile lor
sunt păstrate. Nu s-au modificat instrucțiuni Sony, per-CPU, excepții, CFI sau
secure boot. Nu s-a efectuat decriptare, extragere de chei, download de firmware
sau instalare de software pe consolă. `main` rămâne nemodificat; fără push.

Milestone-ul Sony cel mai îndepărtat rămâne **105 instrucțiuni retrase, #GP(0)
la instrucțiunea 106, RIP `ffffffff9ea9263d`**, cu exact originea RAX demonstrată
în Phase 12. Nu există inițializare completă, banner, configurare de dispozitive
sau scheduler Sony demonstrat. Această fază stabilește limita modelului de boot
și criteriul pentru următorul input autentic, fără un nou workaround.
