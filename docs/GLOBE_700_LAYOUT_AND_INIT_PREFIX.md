# Globe 7.00 — layout investigat și intrare în prima rutină

**28 de instrucțiuni originale verificate în noua probă; prima rutină de
inițializare a fost atinsă și a scris în BSS. Rutina nu s-a încheiat.
Inițializarea completă a kernelului și execuția Sony userspace nu sunt demonstrate.**

Continuare din `8dda80b2790ee8d854037096442b71caddead920`, la 16 noiembrie 2026,
pe `experimental/phase3-boot`, în proiectul existent `<repo>`. Commitul livrării
se identifică prin `git log -1 --format=%H -- docs/GLOBE_700_LAYOUT_AND_INIT_PREFIX.md`.
`main` este păstrat la `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Fără push.

## 1. Implementare

- `ps5lab/globe_layout.py`: verificare read-only a destinațiilor RELA, limitelor
  qword/pagină, addend-urilor externe și corespondențelor pointerilor cu `kdata`.
- `scripts/analyze-globe-layout.py`: comparație completă cu **pyelftools**, plus
  disasamblări independente **Capstone/GNU objdump** pentru prefixul admis.
  Identifică tranziția de offset din `kdata`, fără a transforma originalele.
- `ps5lab/globe_prefix_probe.py`: experiment finit, cu exact 28 de instrucțiuni
  admise, verificarea registrelor și a efectelor fiecărui store. Refolosește
  `QemuSession`, `Remote`, politica CPU, constructorul de paginare și loaderul
  NASM existente. ELF-ul, instrucțiunile și QEMU nu sunt patchuite.
- Loaderul existent primește macro-uri opționale pentru argumentele de laborator.
  **Buildul implicit rămâne byte-identic cu loaderul probei anterioare de patru
  instrucțiuni.** Receiptul vechi și probele vechi nu sunt suprascrise.
- `scripts/verify-globe-prefix.py`: recalculare offline din transcript, registre,
  bytes originali, hashuri și tabelele citite efectiv din QEMU; fără relansare.

## 2. Ce s-a clarificat despre layout

Kernelul păstrează SHA-256
`8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
Parserul existent și pyelftools coincid pentru **fiecare** dintre cele 67.212
înregistrări RELA, inclusiv target, tip, simbol și addend. PT_DYNAMIC și
dimensiunile segmentelor sunt citite independent. Nu este o diferență de parser.

| Observație verificată | Implicație și limită |
| --- | --- |
| Ultimul PT_LOAD se termină la `ffffffff846d9bf8` | Prima destinație neacoperită este exact această limită |
| 14.970 scrieri externe, până la capătul exclusiv `ffffffff84701870` | Necesită minimum 162.936 bytes suplimentari doar pentru scrieri; nu dovedește dimensiunea completă a imaginii |
| Rotunjirea la 4 KiB lasă **14.873** scrieri în afară | Rotunjirea unei pagini nu rezolvă problema |
| 5.095 addend-uri indică adrese în afara PT_LOAD; maxim `ffffffff847537d0` | Acoperirea destinațiilor de scriere nu acoperă automat obiectele indicate |
| Toate cele 14.970 de addend-uri externe sunt nenule | O extensie de zerouri nu recuperează inițializatorii, restul câmpurilor sau obiectele lor |
| Rutina originală `ffffffff80bccc10` întoarce `ffffffff846d9bf8` | Limita este și în cod; numele simbolului și rolul exact al getterului rămân necunoscute |
| Grupul extern are stride-uri 8/16/24 între scrieri | Sunt legături structurate, nu offseturi aleatoare |

Exemplele externe leagă adrese din cod de șiruri precum `%s[%d]` și
`fpd kthread suspend async failed`, plus alte obiecte externe. Primul site
`ffffffff804d0181` este o instrucțiune CALL într-o secvență diagnostică reală.
Aceasta susține ipoteza unei tabele de metadata diagnostice; **rolul, formatul
complet și politica sa originală de alocare nu sunt stabilite**.

Rezultatul nu permite alegerea între header reconstruit incomplet, secțiuni
externe omise sau o politică de loader specifică. Nu am aplicat o „corecție”
de dimensiune. ELF `p_align` impune congruența adreselor/offseturilor, nu
recuperarea unor bytes lipsă: [specificația program headers](https://gabi.xinuos.com/elf/07-pheader.html).
PT_PHDR gol și p_paddr înalte rămân problemele de interpretare deja documentate.

### Relația cu kdata

Sunt 2.401 ancore unice de pagini RO nenule cu ajustare 0 și 213 cu ajustare
-4 KiB. Ultima ancoră înaintea tranziției este la offset RO `0x9ee000`;
următoarea este la `0x9f0000`, potrivită cu `kdata+0x9ef000`.
Pagina ELF intermediară `RO+0x9ef000` are **3.895 bytes nenuli** și nu are o
potrivire de pagină exactă în primii 80 MiB de `kdata`. Nu este padding zero.
Aceasta localizează discrepanța; nu stabilește singură care artefact omite sau
modifică pagina.

La corespondențele specificate, voturile pointerilor susțin numeric slide-ul
`0x13c60000`: 12.564 la ajustare 0 și 38.440 la -4 KiB. Aceste mulțimi nu sunt
prezentate drept pointeri unici cumulați ori checkpoint autentic. Nu folosim
numele fișierului ca singură dovadă a slide-ului.

Câmpurile salvate de bootstrap au candidați utili în dump la ajustare -4 KiB:
`8446d230 → 1833c000`, `8446d238 → 0`, `8446d240 → 13c60000`,
`8446d248 → 0`, selectorul la `844a6b80 → 1fe`. Sunt **valori dintr-un dump
runtime, sub o ipoteză de corespondență**, nu valorile originale ale stivei și
memoriei joase. Ipoteza ajustării 0 este păstrată în JSON pentru comparație.
Nu au fost importate în QEMU.

## 3. Contractul de intrare și justificarea probei

[FreeBSD locore.S, commit fixat](https://github.com/freebsd/freebsd-src/blob/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/amd64/amd64/locore.S)
documentează dword-urile modulep/kernend la RSP+4/+8 și transferul spre
hammer_time/mi_startup. În Globe, codul verifică separat unitatea de pagină:
cei doi parametri sunt copiați și deplasați cu 12 biți. Consumatorul ulterior
al primului ajunge prin thunk-ul verificat CFI la `ffffffff80bc72a0`, care caută
metadata de tip `elf kernel` / `elf64 kernel`. Al doilea este salvat și apoi
folosit în aritmetica alocării/stivei. Acestea susțin puternic interpretarea
modulep și physfree/kernend; nu recuperează simboluri sau valori de boot Sony.

Noua probă admite doar codul de dinaintea citirii necunoscute `0x9bf4c`.
**În acest prefix**, argumentele sunt numai citite de pe stivă, copiate,
deplasate și unul este salvat. Nu sunt dereferențiate, nu sunt executate
relocări și nu se accesează tabela externă. Toate instrucțiunile și toate
accesările stivei/BSS rămân în mapările originale deja verificate.
Această verificare locală justifică prefixul; nu validează un handoff complet.

Handoff-ul nou este explicit de laborator:

- RSP `0x70fe0`, în aceeași pagină anonimă RW/NX `[0x70000,0x71000)`.
- Dword-uri `[0,0x144ca,0x144cb]` la RSP. Sunt PFN-uri ale rezervărilor
  laboratorului calculate după staging, **nu valori Sony recuperate**.
- O pagină rezervată la PA `0x144ca000`, capăt `0x144cb000`. Nu conține
  înregistrări preload fabricate și nu este mapată ca adresă virtuală joasă.
- PT_LOAD nemodificate, aceleași adrese de staging, 512 MiB, un vCPU, același
  QEMU custom și aceeași politică CPU strictă. `kdata` nu este încărcat.
- CR0 `80010033`, CR3 `200000`, CR4 `20`, EFER `d00`, CS/SS `8/10`;
  FS_BASE/GS_BASE/KERNEL_GS_BASE zero. Prefixul nu consumă GS.
- Pagina `0x9b000` rămâne nemapată. Breakpoint hardware la `ffffffff80bc908e`;
  handlerul sintetic fail-stop nu recuperează excepții.

Nu am preluat valori sau patchuri din mediul de referință 13.60.

## 4. Execuția efectivă

Un singur proces QEMU Sony nou, în
`runs\20261116T071631.503915Z-globe700-init-prefix`.
Watchdog de 15 secunde, limită de trace 8 MiB, fără NIC, discuri ori acces
guest la filesystemul host. Numai canale QMP/GDB loopback și readback-uri
în directorul propriu. Timeoutul nu a fost atins; închidere controlată, exit 0.

**28 de pași verificați**: nouă instrucțiuni de entry și 19 din prima rutină,
cu 24 de instrucțiuni distincte în plus față de frontiera anterioară. Transcriptul
are un `c` și 28 de `s`, fără scrieri de registre/memorie GDB, detach sau
breakpoint software. Bytes-ii fiecărui pas sunt cei din ELF-ul original.

| Milestone | Dovezi |
| --- | --- |
| Primul CALL original | `ffffffff8045029f → ffffffff80bc9030`; returul `ffffffff804502a4` scris real pe stiva kernelului |
| Intrare în prima rutină | Prologul original și stiva internă `ffffffff83631030` executate |
| Inițializare BSS observabilă | Store-ul de la `ffffffff80bc9064` schimbă dword-ul `ffffffff8446d228` din 0 în 1 |
| Parametru salvat real | Store-ul de la `ffffffff80bc9087` scrie qword-ul `144cb000` la `ffffffff8446d230`, după SHL |
| Frontieră nouă | RIP `ffffffff80bc908e`, înainte de `mov rax,[0x9bf4c]` |

Celelalte trei stores BSS de zero sunt verificate ca instrucțiuni retrase și
readback-uri egale, fără a pretinde că au schimbat o valoare inițial diferită.
Nu există excepție CPU observată în fereastra Sony; **nu raportăm un #PF
neprodus**. Tabelele capturate confirmă lipsa mapării pentru metadata joasă.
Toate cele 17.613 mapări și permisiunile lor sunt reverificate offline.
Toți bytes-ii file-backed ai celor patru segmente rămân identici înainte/după.

Starea finală: RSP `ffffffff83630fd0`, RBP `ffffffff83631020`,
R14 `144ca000`, R15 `144cb000`, CR2 zero. Registrele complete sunt în report.json.
Rutina este compatibilă structural cu hammer_time; nu îi atribuim un nume
Sony oficial. Nici primul său helper de la `ffffffff80d3b9f0` nu a fost executat.

## 5. Blocajul exact și primul proces Sony

Blocaj imediat: contractul celor trei qword-uri `0x9bf4c`, `0x9bf54`,
`0x9b6f4`, împreună cu relația dintre selectorul virtual, baza/slide-ul și
delta fizică utilizate ulterior. Valorile salvate din `kdata` sunt indicii,
fără un checkpoint și o hartă fizică originale coerente. Nu le copiem ca
soluție autentică. Nu este demonstrat un defect nou al emulatorului.

Blocajul separat de layout rămâne politica/conținutul obiectelor externe
PT_LOAD. Există dovezi împotriva unei simple rotunjiri sau extensii BSS,
dar nu există încă o corecție completă validată independent.

Pentru primul proces Sony trebuie mai întâi depășite acestea, încheiată
inițializarea originală a CPU/per-CPU, VM, thread/proc și SYSINIT, apoi
implementate dependențele hardware efectiv întâlnite, accesul la root/system
și loaderul nativ de userspace. ELF-urile Devkit existente rămân inputurile
pentru acea etapă. **Nu am pornit un proces demonstrativ sau alt OS și nu
am trecut prematur la SceSysCore/SceShellCore ori compatibilitate de jocuri.**

## 6. Teste și reproducere

**152 teste Python/qtest trecute, fără skip**, inclusiv opt teste noi pentru
limite qword/pagină, goluri între segmente, overflow, RELA cu simbol,
corelații de pointeri și respingerea dovezilor de execuție alterate. Controalele
negative modifică opcode, RSP la CALL, store BSS, GS și flaguri definite.
Testele trace-ului folosesc captura reală salvată; nu relansează kernelul.
Nu au fost relansate suitele ample Alpine/SMP/grafice/Vulkan: QEMU și CPU
nu au primit modificări. Testele qtest din suita Python sunt probe proprii.

```powershell
# Pachete numai pentru analiza statică independentă, în mediul izolat existent:
uv pip install --python build\globe-analysis-venv\Scripts\python.exe -r scripts\globe-analysis-requirements.txt
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts\analyze-globe-layout.py

# Numai preflight, nu execuție:
python scripts\run-globe-prefix-once.py
# Verifică exclusiv dovada deja salvată:
python scripts\verify-globe-prefix.py
# Recalculează analiza de două ori și leagă artefactele prin hashuri:
python scripts\record-globe-milestone.py
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
```

Comanda `python scripts\run-globe-prefix-once.py --execute` a fost folosită o
singură dată. Receiptul nou împiedică repetarea automată. Nu se șterge pentru
a repeta aceeași ipoteză. O schimbare concretă și un experiment separat sunt
necesare pentru continuare. Manifestul leagă sursele, analizele, testele și
dovezile; binarele Sony și readback-urile complete rămân în `runs`, ignorat de Git.
