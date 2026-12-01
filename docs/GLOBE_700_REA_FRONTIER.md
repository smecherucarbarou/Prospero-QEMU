# Globe 7.00: REA/Ghidra și frontiera blocului de boot

17 noiembrie 2026. Rezultatul verificat este **17.280 de instrucțiuni originale
Sony într-un singur experiment cu MSR-uri sintetice**. Nu s-a executat o nouă
continuare Sony în această sesiune. Frontiera rămâne `FFFFFFFF808C483F`.
REA/Ghidra funcționează local, inclusiv prin lansatorul MCP înregistrat în Codex.

## Starea recuperată și conservarea

Repository-ul a fost găsit pe `experimental/phase3-boot`, HEAD
`e3db31bb1aefaa60cf05122c27d91531f471201c`. Experimentul MSR ulterior era
necomis: trei fișiere modificate și surse/dovezi noi. Au fost inspectate și
păstrate; snapshot-ul inițial este `runs/rea-initial-worktree.zip`, cu
inventarul și hashurile în `evidence/globe700-rea/initial-state.json`.

Sunt inventariate 485 de intrări binare originale și 11 executabile QEMU.
Kernelul original rămâne SHA-256
`8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
Kdata rămâne `9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e`.
`main`, firmware-ul, capturile și executabilele istorice sunt păstrate.
Nu s-a făcut push și nu s-a transmis niciun fișier Sony către un serviciu extern.

QEMU experimental folosit de captură are SHA-256
`a4a71de08cae97be9cefb90465f3147dc84b9c6ff62824fe00f1fe9da97cbb4b`.
Sursa de bază este QEMU `98b060da3a4f92b2a994ead5b16a87e783baf77c`.
Lanțul `0001..0006` a trecut verificarea din `prepare_qemu.py`, iar fișierele
sursei CPU corespund hashurilor din raportul compilării experimentale.
Nu a fost necesară recompilarea QEMU.

## Instalarea verificată

Sursa oficială este [morluto/rea](https://github.com/morluto/rea).
Documentația și codul consultate sunt la revizia
`05be423acbdf3a56673bdbd3004e4b500c0f5217`; pachetul instalat din registrul
oficial este **`rea-agents@6.9.0`**. Metadata npm nu publică un `gitHead`;
revizia checkout-ului și identitatea pachetului sunt raportate separat.

Au fost reutilizate WSL2 și Ubuntu 26.04.1 x86-64 existente. Lipseau Node și
Ghidra/JDK Linux. Au fost instalate:

| Componentă | Selecție și dovadă |
| --- | --- |
| Node | `24.22.3`, distribuția oficială nodejs.org, verificată cu SHASUMS256 |
| REA | npm global într-un prefix izolat, `--ignore-scripts`; fără script de instalare descărcat |
| Ghidra | `12.1.4`, distribuția oficială NSA, SHA-256 `ddac49f903da9d5bac833e5cc79395098b9c33cfd3279be5f31bd00387d2d4db` |
| JDK | OpenJDK `21.0.13.0.3`, pachetul oficial Ubuntu, full JDK x64 |
| Compilator ELF mic | GCC din Ubuntu; binarul test nu a fost executat |

Ghidra 12.1.4 a fost aleasă deoarece este versiunea verificată de provider,
cu JDK 21. Ultima distribuție observată, 12.2, cere JDK 25. Node Windows
24.14.1 nu satisface cerințele REA selectate; instalarea sa și JDK-ul Windows
nu au fost schimbate. Cerința pachetului REA este
`^22.23.4 || ^24.22.1 || >=26.12.1`.

Mediul este în `$HOME/.local/opt/ps5-rea/env.sh`. Heap-ul efectiv
măsurat este `-Xmx1024M`, cu afinitate CPU `0-1`, două fire GC și două fire
de compilare JVM. RSS este în `resources.json`; heap-ul nu reprezintă o
limită asupra memoriei totale. Providerul deschide o copie privată a bazei.
Nu au fost schimbate politici Windows și nu au fost instalate alte motoare RE.

Comenzile `rea --help`, `doctor --json`, `providers --json`, `capabilities
--json` au rapoarte în directorul de dovezi. Providerul Ghidra este disponibil;
doctorul general semnalează și motoare opționale neinstalate/skill absent.
Acestea nu sunt prezentate ca o verificare generală verde. ELF-ul mic a fost
inspectat și decompilat efectiv, cu rezultatul `add(3,4)` recuperat.

Setup-ul oficial a fost previzualizat și aplicat pentru clientul Codex Linux,
cu `--client codex --skill=false`. Pentru aplicația Windows s-a adăugat
serverul **`rea-globe700`**, care pornește REA prin `wsl.exe`, reutilizând
proiectul Globe. Backup:
`~/.codex/config.toml.before-rea-20261117`.
Configurațiile precedente sunt păstrate. Normalizarea CLI care eliminase
`args=[]` de la `node_repl` a fost corectată, restaurând conținutul anterior.

`test-rea-mcp.py` a lansat exact comanda din configurația Windows, a negociat
protocolul MCP, a enumerat 117 tools și a obținut de la Ghidra opcode-ul
`488b00` și pseudocodul funcției frontierei. Este dovadă asupra lansatorului
și providerului. Sesiunea Codex deja deschisă nu a descoperit dinamic noul
server; tool-urile lui devin disponibile într-o sesiune nouă. CLI-ul verificat
a fost folosit pentru investigația curentă.

## Importul Sony și testul de acceptare

ELF-ul original a fost copiat într-un workspace Linux separat, cu permisiuni
`0444`, iar hashul copiei a fost verificat. Importul automat REA/Ghidra a
expirat după **330.000 ms**; rezultatul exact `provider_timeout` și output-ul
incomplet sunt în `sony-original-inspect.json`. Nu a fost confirmat OOM.
Nu declarăm analiza automată a originalului finalizată și nu am repetat-o.

`prepare-globe-ghidra.py` produce o reprezentare exclusiv pentru analiză:
aceleași patru PT_LOAD, aceleași VA canonice, offseturi, permisiuni, filesz și
memsz. Elimină PT_PHDR/PT_DYNAMIC din tabelul selectat și nu publică secțiuni.
Nu aplică relocări, nu adaugă sufixul extern și nu modifică bytes încărcabili.
Originalul era deja ET_EXEC. Reprezentarea are SHA-256
`c16947c359fad8006d68454f1f8cd8a4660c9ad302b62def8c9cb891ed7bf828`.

Scriptul Java verifică **toți cei 54.599.099 bytes file-backed** din memoria
Ghidra față de original, apoi pregătește șapte ferestre țintite fără analiza
întregii imagini. Bazele rămân în Linux, în
`$PS5LAB_ANALYSIS_DIR/projects/globe700.gpr`, în afara Git. Unele ferestre
suplimentare sunt doar fragmente; nu pretindem inventar complet de funcții.
Numele `analyst_<VA>` sunt etichete explicite ale analistului.

| Funcție originală | Instrucțiuni comparate | Transferuri directe | Operanzi RIP-relative |
| --- | ---: | ---: | ---: |
| CPU `FFFFFFFF80A19C30` | 122 | 17 | 16 |
| EFI `FFFFFFFF80BCDE40` | 171 | 47 | 24 |
| Frontieră `FFFFFFFF808C47F0` | 123 | 11 | 41 |

REA, Ghidra Listing și Capstone coincid pentru bytes, limite, ținte directe
și adresele operanzilor RIP-relative. GNU objdump confirmă independent întreaga
funcție a frontierei. Există limite explicite: 22 de referințe EFI și opt
referințe ale frontierei nu sunt materializate în Reference Manager în acest
proiect țintit; operandul afișat este corect. Inventarul de xrefs trebuie
completat cu scanarea brută. Pseudocodul CPU elimină blocuri considerate
inaccesibile; EFI semnalează propagare de tipuri instabilă. Aceste interpretări
nu înlocuiesc assembly-ul. Dovezi: `rea-acceptance.json` și dosarele funcțiilor.

## Fluxul exact al adresei

Funcția este `[FFFFFFFF808C47F0, FFFFFFFF808C4A8F)`, cu RET la `...4A8E`.
Apelul direct observat este `FFFFFFFF80BC9FDE -> FFFFFFFF808C47F0`.
Registrul care formează adresa citită este **RAX**. Argumentele apelantului
nu contribuie: funcția folosește două globale și constante imediate.

```text
808C47F7  movsxd rbx, dword [FFFFFFFF84418BE8]  ; RSP: 0
808C47FE  mov    eax, dword [FFFFFFFF84418BE4]  ; RSP: 0
808C4824  shl    rax, 39
808C4828  shl    rbx, 30
808C482C  or     rbx, rax
808C482F  movabs rax, FFFF80000009B6C4
808C4839  or     rax, rbx
808C483F  mov    rax, [rax]                  ; NEEXECUTAT
808C4842  mov    [FFFFFFFF841BEE70], rax       ; următorul consumator
```

Cele două globale sunt în BSS declarat. Fișierele segmentelor nu furnizează
bytes la ele; în RAM-ul proaspăt QEMU citirile RSP măsoară zero. Nicio scriere
Sony retrasă din captură nu le-a modificat. Nu provin din PFN-urile preload,
din delta fizică sau din cele trei qword-uri anterioare.

Scanarea RX identifică scrierile directe în rutina pmap `FFFFFFFF80AA3480`:
`...3550`, `...355A`, `...3615`, `...365D`. Primele două stabilesc condițional
510/0; celelalte derivă indici din date generate de rutina nativă. Apelul pmap
este abia la `FFFFFFFF80BCA010`, după apelul curent de la `...9FDE`.
Pmap nu a fost executată. Nu putem rezolva citirea timpurie presupunând că
această etapă ulterioară va instala direct-map-ul.

CR3 observat este **`00200000`**. Atât tabelele inițiale cât și cele observate
au PML4[256] absent pentru `FFFF80000009B6C4`. Prin urmare, citirea nu are o
adresă fizică tradusă. **`9B6C4` este numai un candidat de offset**, deși
maparea identity separată `9B6C4 -> 9B6C4` există pentru pagina scalarilor.
E820 include candidatul în RAM joasă, dar rezervarea laboratorului admite
doar cele trei qword-uri cunoscute; restul paginii sintetice zero nu este
conținut de firmware autentic.

Funcția copiază ulterior câmpuri de la `9B6CC`, `9B6DC`, `9B6E0`, `9BF48`,
`9BF6C..78` și mai multe buffere, toate formate din aceeași pagină literală.
O rutină vecină, `FFFFFFFF808C4A90`, verifică `MPBS` la offset +4 al bazei
`...9B000` și citește încă un qword la +1154h. Nu a fost executată.
Aceasta susține interpretarea de bloc boot/platformă, nu un nume autentic al
câmpului curent și nu un pointer pmap/vm_page.

`9BF4C`, `9BF54`, `9B6F4` sunt pe aceeași pagină literală în accesările
originale. Kernelul le consumă și le șterge separat. Proximitatea nu oferă
formatul întregii structuri. Kdata conține candidați ai câmpurilor deja copiate,
inclusiv bytes nezero în bufferul de 12 bytes de la `841BEECC`, dar nu un bloc
MPBS intact sau un checkpoint de loader. Nu au fost folosiți ca stare de boot.
Scanarea hash-verificată a 653 de ELF-uri însoțitoare (678.212.872 bytes) nu a
găsit semnătura literală MPBS. Coincidențele de adrese sunt înregistrate separat
și nu reprezintă producători cu flux de control validat.

## Decizia de execuție și verificarea milestone-ului

Sunt confirmate simultan o mapare timpurie lipsă și un contract de conținut
necunoscut. Harta de 512 MiB, cei 15 descriptori EFI, rezervările și vederea
conservatoare cu 28.243 pagini de 16 KiB trec verificarea independentă. Nici
EFI, nici SMAP nu furnizează bytes MPBS. Conversia afină kernel/PA anterioară
nu participă la această adresă. Nu a fost găsită o traducere defectă executată.

Informația minimă lipsă este un producător original verificat sau un bloc MPBS
pre-entry coerent, plus contractul de mapping/PA/ownership al loaderului înainte
de pmap. Fără acestea nu există o corecție justificată. Frontiera a fost păstrată;
nu s-a mapat o pagină zero și nu s-a repetat același experiment Sony.

Verificatorul independent avea un `return` prematur pentru profilul sintetic.
Acum execută și controalele comune: snapshot-uri RX nemodificate, modificări
file-backed RW explicate prin scrieri verificate, PTE/permisiuni, carantină,
payload/EFI/E820 și izolarea lansării. Vectorii de excepție sunt recalculați din
trace-ul QEMU brut. Patru regresii verifică respingerea mutațiilor RX și a
modificărilor RW fără scriere explicată. Verificarea nu lansează QEMU.

Rezultatul final păstrează **17.280**, nu suma mai multor capturi: 17.348 de
evenimente RSP includ 68 de evenimente REP parțiale excluse. WRMSR
`C000010F=1` se retrage la `FFFFFFFF80A19E0F`, iar RIP devine natural `...9E11`.
372 de call/return sunt potrivite și 14 readback-uri QMP sunt corelate.
Strict, aceeași bază rămâne separat **15.842 = 15.806 + 18 + 18**.

CPU init, cache init, conversia EFI și callback-ul EFI/SMAP au returnat în
captura sintetică existentă; nu sunt rutine suplimentare returnate în sesiunea
curentă. RET CPU este `FFFFFFFF80A19E13`; RET EFI este `FFFFFFFF80BCE0FB`.
Main init nu a returnat, pmap/VM nu s-au încheiat, SYSINIT/scheduler/userspace
nu au fost atinse. Modelul MSR opt-in este o ipoteză de laborator, fără
autentificare hardware Sony, cu profilul strict păstrat separat.

## Reproducere și validare

Din PowerShell, cu Python-ul proiectului și pachetele de analiză:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
$env:PS5LAB_QEMU='build/globe-sony-msr\qemu-system-x86_64.exe'
python scripts/verify-sony-msr-experiment.py
python scripts/analyze-globe-frontier.py
python scripts/test-rea-mcp.py
python scripts/globe-rea.py function 0xffffffff808c47f0 --output runs/frontier.json
python scripts/globe-rea.py decompile 0xffffffff80bcde40 --output runs/efi.json
python scripts/globe-rea.py procedure-references 0xffffffff808c47f0 --direction incoming --output runs/xrefs.json
python scripts/globe-rea.py resolve-native-call-targets 0xffffffff80bc9fde --output runs/call.json
```

Wrapperul verifică identitățile, selectează proiectul local și folosește adresele
virtuale originale. Dovezile JSON REA sunt legate de trace prin scriptul de
analiză. Artefactul de analiză se reconstruiește cu `prepare-globe-ghidra.py`;
importul nou folosește `prepare-globe-ghidra-wsl.sh`, care refuză un proiect deja
existent. `ghidra/export-globe-wsl.sh` exportă măsurători read-only.

Validarea finală: **279/279 teste Python**, fără skip când este selectat QEMU;
EFI/ownership, relocări și SYSINIT incluse. Suita runtime nouă verifică bank-urile
Sony cu/fără LBR, izolare BSP/AP, reset, migrare și configurații incompatibile;
profilurile stricte produc #GP conform așteptării. LBR, FS/GS, adrese canonice
48/57-bit, CPL și guestul obișnuit trec probele. Dovezile sunt în
`runtime/`, `msr-canonical.json`, `privilege.log`, `efi-ownership/`,
`strict-revalidation.json`, `python-tests-final.log` și `manifest.json`.

Modificările sursă finalizează experimentul MSR preexistent și adaugă
verificatorul comun corectat, testele sale, instalarea REA, wrapperul CLI/MCP,
importul/exportul Ghidra și analiza reproductibilă. Nu schimbă comportamentul
memoriei guestului. Bazele Ghidra, ELF-urile derivate, binarele și cache-urile
rămân în afara Git. Dovezile mari sunt și arhivate gzip fără pierderi;
originalele JSON necomprimate sunt păstrate pe loc și pot rămâne neversionate.
