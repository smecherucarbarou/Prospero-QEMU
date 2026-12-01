# MPBS și paginarea timpurie Globe 7.00

Continuare din `bc50d46eff64504bddf34c48787781f0fcbce024`, pe
`experimental/phase3-boot`. REA 6.9.0 și Ghidra existente au fost reutilizate;
nu s-a reinstalat niciun runtime. Nu există încă o corecție justificată care
să furnizeze un bloc MPBS coerent. Instrucțiunea `FFFFFFFF808C483F` rămâne
neexecutată. Noua contribuție este verificatorul independent, proba CPU și
contractul de câmpuri/producători extins, cu dovezi în `evidence/globe700-mpbs/`.

## Adresa și ordinea originală

Funcția începe la `FFFFFFFF808C47F0`, are RET la `...4A8E` și este apelată
direct de la `FFFFFFFF80BC9FDE`. Adresa nu provine din argumentul preload:

```text
808C47F7 movsxd rbx, dword [FFFFFFFF84418BE8]  ; valoare RSP: 0
808C47FE mov    eax, dword [FFFFFFFF84418BE4]  ; valoare RSP: 0
808C4824 shl    rax, 39
808C4828 shl    rbx, 30
808C482C or     rbx, rax
808C482F movabs rax, FFFF80000009B6C4
808C4839 or     rax, rbx
808C483F mov    rax, [rax]                   ; frontiera, fără retragere
808C4842 mov    [FFFFFFFF841BEE70], rax       ; consumatorul imediat
```

Globalele sunt indici PML4/PDPT ai adresei de mapare. Toate cele patru scrieri
directe cunoscute sunt în pmap `FFFFFFFF80AA3480`: `...3550`, `...355A`,
`...3615`, `...365D`. Nu există scrieri la aceste globale în captura Sony
verificată înainte de frontieră. Zero este starea BSS măsurată înainte de
producătorul nativ ulterior; nu dovedește o inițializare Sony omisă.

Ramura `510/0` cere simultan două rezultate nenule, de la `807B6D00` și
`80C870D0(RDI=0xC)`. Analiza REA a primului helper și bytes originali arată:
`807B6D27` testează bitul 2 din `81937064`; `807B6D2E` sare la rezultatul zero
de la `807B6D50` dacă bitul lipsește. Byte-ul este zero într-un PT_LOAD R--
neschimbat. Pentru acest input și politica RO curentă, helperul returnează zero,
iar pmap ar folosi ramura cu indici generați. Nu este justificată substituirea
directă a indicilor `510/0`.

Ramura alternativă produce PML4 din `u8 | 0x100`, excluzând `0x1FF` și un
alt indice salvat, apoi PDPT din `((byte1*2) XOR byte0) & 0x1FC`, excluzând
valori peste `0x1DC` și selectorul kernelului `844A6B80`. Generatorul apelat este
`80D849D0`; nu este declarat un contract Sony autentificat de entropie.

Conversia EFI și inserarea intervalelor au returnat deja în captura existentă:
adapter `80BC73D0`, conversie `80BCDE40`, inserare `80BC88E0`. În continuare,
ordinea originală este:

```text
80BC9FDE call 808C47F0       ; se oprește aici, în citirea MPBS
80BC9FE3 call 80C875F0
80BCA004 call 80BCE130
80BCA010 call 80AA3480       ; pmap, încă neexecutată
```

Apelul MPBS este necondiționat în această porțiune. Nu există dovadă că un
parametru sintetic a sărit un producător anterior al indicilor. Datele trebuie
să fie accesibile înaintea acestei pmap, printr-un contract pre-entry încă
necunoscut. SYSINIT, ulterior revenirii main init, nu poate rezolva retroactiv
această dependență. Harta EFI și cele 28.243 pagini candidate de 16 KiB nu
furnizează conținutul MPBS și nu demonstrează funcționarea VM native.

## Walk-ul fizic independent

Starea capturată: CR0=`80010033`, CR3=`200000`, CR4=`620`, EFER=`D01`, CPL=0,
MAXPHYADDR=40 din CPUID măsurat. PAE, WP, LMA și NXE sunt active; LA57, PCID și
PGE sunt inactive.

| Componentă pentru `FFFF80000009B6C4` | Rezultat |
| --- | --- |
| Canonică la 48 biți | da |
| PML4 / PDPT / PD / PT | `256 / 0 / 0 / 155` |
| Offset în pagina de 4 KiB | `6C4` |
| Adresa fizică a PML4E | `200800` |
| Conținut PML4E inițial și final | `0`, absent |
| PDPTE/PDE/PTE fizice | nu sunt accesate după prima intrare absentă |
| PA pentru accesul original | **nicio traducere** |
| Excepție prezisă dacă s-ar executa | #PF(0); nu este o excepție Sony observată |

`ps5lab/early_paging.py` nu importă builderul sau walkerul vechi. Citește
structurile fizice capturate, verifică CR3, canonicitatea, MAXPHYADDR,
prezența, PS, alinierea, NX și permisiunile cumulate RW/U/S/WP. Distinge bytes
necapturați de o intrare zero. Suportă 4/5 niveluri și frunze 4 KiB/2 MiB/1 GiB;
SMEP/SMAP/PKU/PKS sunt refuzate explicit, fiind necesară stare suplimentară.

Inventarul confirmă **17.624 pagini de 4 KiB** și setul exact de alocări și
permisiuni. Nu apar mapări neașteptate, expuneri noi ale carantinei sau pagini
în afara RAM E820. Rezervările joase preexistente rămân excepții explicite:
pagina BDA, stack-ul și pagina celor trei scalari nu autentifică toți bytes
din paginile hardware. Nu există un DMAP general instalat.

Între tabelele inițiale și finale diferă **117 intrări**, exclusiv prin biți
hardware Accessed/Dirty setați. Nicio instrucțiune Sony retrasă nu schimbă CR3;
nicio scriere guest înregistrată nu poate ajunge în rezervarea tabelelor prin
mapările existente. Schimbările CR4 și EFER sunt înregistrate separat. TLB-ul
nu este capturat: raportul afirmă walk-ul software al stării măsurate.

Într-o copie offline, înlocuirea PML4[256] cu PML4[0] ar traduce adresa la
`9B6C4`, dar creează aliasuri suplimentare respinse de verificatorul de ownership.
În plus, pagina scalară capturată are markerul zero, nu MPBS. Testul nu modifică
guestul, nu execută Sony și nu justifică acea mapare. PA `9B6C4` rămâne o
ipoteză condiționată pentru contractul original.

## Structura și proveniența

Sunt confirmate accesări la offseturi fixe, nu un format complet autodescriptiv.
Rutină de semnătură: `808C4A90`, comparație `MPBS` la +4 la `808C4AB9`, apoi
citire qword la +1154h la `808C4ACE`. Extinderea minimă demonstrată este astfel
`115Ch` bytes, peste prima pagină hardware. Lungimea declarată, versiunea și
checksum-ul structurii nu sunt recuperate.
Intervalul literal ar fi `[9B000,9C15C)`, deci ar atinge două pagini hardware;
nici aliasul identity pentru `9C154` nu este prezent în captura curentă.

Pe lângă câmpurile din rutina frontierei, REA și assembly confirmă:

- `808C44B0` folosește aceeași expresie de bază și copiază `800h` bytes de la
  +744h, cu destinația în RDI; tailcall la `808C44DE -> 80494200`.
- Capătul copiei este exact +F44h, urmat de câmpul de trei bytes +F44h și
  dword-ul +F48h. Scalarii bootstrap vechi sunt la +F4Ch, +F54h și +6F4h.
  Acest tipar susține un layout fix comun; nu autentifică producătorul.
- `808C4881` copiază câmpul +6E0h în `841BEE84`, dar setterul original de la
  `808C4514` îl poate rescrie din EDI. Un cache kdata nu este automat starea
  pre-entry a structurii.

Parserul folosește numai câmpurile și intervalele recuperate. Separă markerul
valid, lipsa bytes, sintaxa completă și autenticitatea, care rămâne falsă.
Dimensiunile și destinațiile încărcărilor scalare sunt comparate cu instrucțiunile
originale; GNU objdump confirmă ferestrele cheie independent de Capstone.

Au fost căutate markerul în kernelul 7.00, kdata, cele două NAND-uri existente
și captura 13.60. Singurele două apariții sunt constante în codul kernelurilor,
nu blocuri de boot recuperate. Absența markerului în date protejate/comprimate
nu dovedește absența conținutului. Nu s-au cerut chei sau extracții hardware.
Scanarea precedentă a 653 de ELF-uri însoțitoare a fost păstrată separat.

## Proba x86 și limitările măsurate

`guest/boot/paging-probe.asm` este un guest propriu, fără bytes Sony, cu 512 MiB
RAM, TCG, fără rețea/discuri host și watchdog de 20 s. Proba compară walk-ul
independent cu 11 accesări CPU, mailbox, cadre de excepție și trace QEMU:
citire/scriere, pagină de 2 MiB, write-protect, NX, lipsă la PT/PML4,
adresă necanonică, bit rezervat și accesări peste granița unei pagini.

**10/11 cazuri coincid exact.** Pentru intrarea cu bit fizic rezervat, QEMU
raportează #PF cu eroare `8`, față de `9` în regula Intel SDM folosită de
verificator. Sursa upstream `excp_helper.c:do_fault_rsvd` setează RSVD fără P.
Această diferență rămâne vizibilă: `architectural_agreement=false` și
`passed=false` în raport, chiar dacă colectarea probei se încheie normal.
Nu este declarată comportare Sony/AMD autentificată și nu s-a schimbat QEMU.
Regula de referință este în [Intel SDM, Page-Fault Exceptions](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-system-programming-manual-325384.pdf).
Diferența nu afectează intrarea MPBS absentă, al cărei rezultat prezis este #PF(0).

Prima probă proprie avea o etichetă de RIP înaintea încărcării imediate din
testul de scriere; eticheta a fost corectată să indice accesul efectiv. Captura
și eroarea inițiale sunt păstrate. Nu s-a modificat cod Sony pentru recuperare.
5 niveluri și frunze de 1 GiB au teste unitare; nu sunt declarate verificate în
această probă CPU.

## Rezultat și reproducere

Nu s-a corectat un mapping guest și nu s-a injectat MPBS. Lipsesc încă bytes
pre-entry coerenți sau un producător original verificat, PA/backing-ul și
contractul aliasului timpuriu. Nicio nouă încercare Sony nu a fost justificată.

Replay-ul independent confirmă separat **17.280** instrucțiuni în configurația
MSR experimentală, cu 68 evenimente REP parțiale excluse, și **15.842** în
configurația strictă (`15.806+18+18`). CPU, cache, EFI și callback-ul EFI/SMAP
au returnat în experimentul istoric; nicio rutină Sony suplimentară nu a returnat
acum. Pmap, main init, SYSINIT și primul proces userspace rămân neatinse.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/verify-early-paging.py
python scripts/analyze-mpbs-contract.py
python scripts/test-early-paging.py --output runs/early-paging-new
$env:PS5LAB_QEMU='build/globe-sony-msr\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
```

REA a analizat suplimentar pmap, verificarea semnăturii, copierea opacă,
condiția de platformă și setterul cache. Extinderea Ghidra este într-o copie
separată a proiectului existent, nu un reimport al ELF-ului original.
Wrapperul REA păstrează comportamentul implicit și acceptă opțional
`GLOBE_REA_PROJECT_PATH` pentru această copie. Bazele rămân în afara Git.

Dovezile principale: `paging-validation.json`, `mpbs-contract.json`,
`mpbs-fields.json`, `paging-guest/report.json`, `baseline-replay.json`,
`cpu-runtime/runtime-suite.json`, `python-tests-final.log`, `preservation.json`
și `manifest.json`. Suita runtime Sony MSR opt-in, profilurile stricte, LBR,
FS/GS, reset și migrare au fost retestate. Toate inputurile și capturile vechi
sunt păstrate; nu s-a făcut push.
Suita Python finală are **304/304 teste trecute**, fără skip, incluzând 25 de
teste noi. Acest rezultat este separat de neconcordanța observată în unul
dintre cele 11 cazuri ale probei CPU de paginare.
