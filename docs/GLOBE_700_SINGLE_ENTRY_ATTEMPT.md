# Globe 7.00: o singură probă de execuție controlată

**Prima instrucțiune a executat efectiv. Patru instrucțiuni originale au fost
verificate prin single-step și efecte arhitecturale. Nicio funcție de inițializare
nu a fost atinsă. Nicio excepție CPU observată în fereastra Sony.**

Rulare autorizată explicit de utilizator, la 16 noiembrie 2026 în fusul
Europe/Bucharest, continuând `<repo>`, `experimental/phase3-boot`, de la
`89f472ef88af53bcf3d0d9416d7dd16e61eee53a`. Directorul rulării folosește UTC:
`runs\20261115T221557.844312Z-globe700-single-entry-attempt`.

## Input și limita autorizării

Kernelul original:
`research\Prototype Globe PS5 Devkit Files\extracted\700_t_manu_kernel.elf`,
54.664.635 bytes, SHA-256:

```text
8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e
```

A fost pornit **un singur proces QEMU**, custom-ul existent, SHA-256
`1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc`.
Kernelul nu a fost executat pe Windows. TCG a executat întâi infrastructura
standard BIOS/Multiboot și loaderul sursă al laboratorului, apoi instrucțiunile
Sony observate. Numărătoarea de mai jos se referă exclusiv la kernelul furnizat.

O înregistrare durabilă `evidence/prototype-700-entry/attempt-claimed.json`,
creată exclusiv, împiedică o relansare automată a acestui experiment. Nu a fost
făcută o a doua încercare, nici pentru validare. Launcherul anterior pentru
captura 13.60 și proba anterioară de staging au rămas nemodificate.

## Execuția verificată

Observerul existent `Remote` a folosit citiri RSP, breakpoints hardware și
single-step. Transcriptul conține un `c` pentru atingerea entry-ului și patru
comenzi `s`; nu conține scrieri GDB în memorie/registre sau breakpoints software.
Bytes-ii fiecărei instrucțiuni au fost comparați cu originalul înainte de pas.

| Pas | RIP înainte | Instrucțiune originală | Dovadă după pas |
| --- | --- | --- | --- |
| 1 | `0xffffffff80450280` | `mov word [0x472],0x1234` | RIP `0xffffffff8045028a`; memoria `0000` → `3412` |
| 2 | `0xffffffff8045028a` | `push 2` | RIP `0xffffffff8045028c`; RSP `0x71000` → `0x70ff8`; qword scris = 2 |
| 3 | `0xffffffff8045028c` | `popfq` | RIP `0xffffffff8045028d`; RSP revine la `0x71000`; RFLAGS = 2 |
| 4 | `0xffffffff8045028d` | `mov rbp,rsp` | RIP `0xffffffff80450290`; RBP `0` → `0x71000` |

**Ultima instrucțiune executată și verificată:** `mov rbp,rsp`, bytes `48 89 e5`,
la `0xffffffff8045028d`. Primele patru instrucțiuni nu includ niciun apel.
Primul apel de inițializare din entry este abia la `0xffffffff8045029f` și nu
a fost executat. Trace-ul tradus este doar o coroborare; dovada principală
constă în stările debuggerului și modificările reale de memorie/stivă.

## Oprirea și primul blocaj

Oprire controlată la **`0xffffffff80450290`**, înainte de:

```text
8b 7d 04    mov edi,[rbp+4]
```

Operandul ar citi patru bytes la **`0x71004`**, din pagina argumentelor inițiale
ale loaderului. Semnificația și valoarea originală Sony nu sunt cunoscute.
Pagina a fost lăsată deliberat nemapată, iar observerul s-a oprit înaintea
accesului, conform cerinței de a opri la prima dependență necunoscută.
Walk-ul tabelelor citite efectiv din QEMU confirmă PTE = 0.

**Nu a fost observată o primă eroare #PF/#GP/#UD.** Vectorii de excepție din
fereastra kernelului sunt `[]`; CR2 a rămas 0. Nu declarăm un page fault care
nu s-a produs. Blocajul este lipsa contractului argumentului, iar alegerea
paginii de gardă este a experimentului, nu o proprietate Sony demonstrată.

## Întreaga stare sintetică relevantă

Acest handoff este exclusiv de laborator. Nu este un contract autentic Sony.

- RAM 512 MiB, un CPU EPYC cu opțiunile arhitecturale existente ale proiectului,
  TCG single-thread, un singur instruction per TB pentru observabilitate.
- Kernelul a fost încărcat folosind aceleași extente PT_LOAD și originea fizică
  de staging `0x10000000`. Fiecare VA din segmente a fost mapat la acea poziție
  fizică de laborator; `p_paddr` Sony nu a fost reinterpretat drept hartă fizică.
  Entry-ul virtual `0xffffffff80450280` corespunde fizic lui `0x10240280`.
  Câmpul JSON `segment_mapping` păstrează planul vechi de staging, inclusiv
  flagurile sale descriptive fără execuție. Acestea descriu numai acel plan de
  adrese; noua autorizare și handoff-ul sintetic de nivel superior definesc
  execuția limitată efectuată aici. Distincția este în `handoff-notes.json`.
- Pagini de 4 KiB, tabele la PA `0x200000`, lungime **167.936 bytes**.
  Toate cele **17.613 pagini mapate** au fost verificate offline din copia
  tabelelor citită după execuție. Permisiunile PT_LOAD sunt aplicate: cod R-X,
  date NX și writable doar conform flagurilor. CR0.WP și EFER.NXE sunt active.
  Ultima pagină parțială implică rotunjirea obișnuită hardware; headerul și
  dimensiunile logice PT_LOAD nu au fost extinse.
- Memoria joasă: numai pagina identitate `[0,0x1000)` este RW/NX. Loaderul a
  inițializat explicit word-ul `0x472` cu 0 ca țintă de observație; kernelul
  original a scris apoi `0x1234`. Această inițializare nu este metadata Sony.
- Stiva anonimă RW/NX: `[0x70000,0x71000)`, RSP inițial **`0x71000`**.
  Sunt disponibile spațiu pentru `push` și un eventual frame de excepție.
  `[0x71000,0x72000)` rămâne nemapat; **nu au fost furnizate argumente Sony**.
  Loaderul propriu lasă valoarea 2 la `0x70ff8` prin ultimul său PUSH/POPFQ.
  Nu presupunem că întreaga pagină este zero. Formularea inițială „zero RAM”
  din plan este clarificată în `handoff-notes.json`, păstrând rapoartele brute.
  PUSH-ul kernelului este dovedit prin RSP/RIP, nu prin schimbarea acelei valori.
- Loaderul sursă, GDT și IDT sunt în pagina RX de la `0x100000`.
  IDT sintetic: 32 gates către handlerul fail-stop `0x1000ed`, fără recuperare
  sau IRET. Nu a fost invocat în această probă; nu pretindem validarea lui
  dintr-o excepție care nu s-a produs.
- CR0 **`0x80010033`**, CR3 **`0x200000`**, CR4 **`0x20`**, EFER **`0xd00`**.
- CS = `0x08`; SS/DS/ES = `0x10`; FS/GS selectors = 0.
  FS_BASE, GS_BASE și KERNEL_GS_BASE au fost setate explicit la 0 ca baseline
  sintetic. Nicio instrucțiune GS-relative nu a fost executată și aceste valori
  nu sunt declarate corecte pentru bootul Sony.
- Toate GPR-urile au fost inițial zero, cu excepția RSP; RIP a fost atins prin
  saltul loaderului sursă. RFLAGS inițial = 2. După patru pași, RBP/RSP sunt
  `0x71000`, RIP este `0xffffffff80450290`, iar controalele CPU sunt neschimbate.
- Pagina `0x9b000`, inclusiv viitoarele intrări `0x9bf4c`, `0x9bf54` și
  `0x9b6f4`, nu este mapată. Nu există DMAP inventat, per-CPU sau structuri
  runtime fabricate; `kdata` nu a fost încărcat.

Valorile complete ale registrelor înainte/după fiecare instrucțiune, HMP,
segmentele, selectors și bazele FS/GS sunt în `report.json` și transcript.
`tables-before.bin` și `tables-after.bin` conțin numai tabele sintetice, inclusiv
biturile A/D observate; `handoff.json` explică mapările și hashurile surselor.

## Izolare, timeout și integritate

Timeout automat **15 secunde**, activ înainte de pornirea QEMU, cu watchdog
care poate termina numai procesul copil deținut de experiment. Există și o
limită de trace de 8 MiB. Niciuna nu a fost atinsă; QEMU a ieșit cu cod 0.

Fără placă de rețea guest, fără discuri host sau imagini writable atașate.
QMP și GDB sunt numai canale de control loopback ale procesului. Fișierele de
log/readback sunt în directorul izolat al rulării. Observerul a păstrat
conexiunea până la închiderea QEMU, fără detach care ar putea relua guestul.
Cele șase avertismente EPYC/TCG deja cunoscute sunt păstrate în stderr;
proba nu certifică întreaga compatibilitate CPU PS5.

Toți bytes-ii file-backed ai celor patru segmente au fost hashuiți din RAM
înainte și după secvență și sunt identici cu originalul. ELF-ul original,
fișierul `kdata`, QEMU și lucrările anterioare au fost păstrate. Nu au fost
aplicate relocări, corectate headere, extinse PT_LOAD, adăugate relocări lipsă,
modificate instrucțiuni Sony sau ocolite controale de securitate.

## Revenirea la relocări și contractul original

După această singură rulare am continuat **numai static**:

1. Am reverificat cele 67.212 relocări și cele **14.970 destinații neacoperite**.
   Prima este `0xffffffff846d9bf8`, capătul exclusiv al ultimului PT_LOAD;
   ultima scriere ajunge la `0xffffffff84701870`. Discrepanța de 162.936 bytes
   rămâne nerezolvată. Nu a fost reparată pentru experiment.
2. Pentru acele 14.970 destinații am testat două comparații aritmetice cu
   `kdata`: ajustare de offset 0 sau -4 KiB și ipoteza de slide `0x13c60000`.
   **0 potriviri** cu `addend + slide` în ambele probe. La ajustare 0 au fost
   2.530 qwords zero și 12.440 alte valori; la -4 KiB, 2.575 zero și 12.395
   alte valori. Nu este o căutare exhaustivă și nu demonstrează ce layout este
   corect sau că artefactele sunt incompatibile. Nu recuperează stare de boot.
3. Următorul prerechizit concret este originea, semnificația și valorile
   originale ale argumentelor de la RSP+4/RSP+8, împreună cu metadata joasă,
   harta fizică și politica originală de relocare. Sunt necesare un contract
   original verificabil și o imagine/layout care explică toate destinațiile,
   sau un checkpoint RAM+CPU coerent dacă artefactul este runtime-dependent.

Putem continua cercetarea pe cod real în clar. **Nu este justificată acum
continuarea execuției către inițializare prin completarea unor valori ghicite.**
Patru instrucțiuni executate nu demonstrează boot PS5 sau defect QEMU.

## Verificare fără altă execuție

Comanda folosită o singură dată a fost `python scripts\run-globe-entry-once.py`.
Înregistrarea existentă împiedică repetarea acestui experiment.

Pentru verificarea offline a rezultatului și reluarea analizei statice:

```powershell
python scripts\record-globe-entry-result.py
```

Aceasta nu pornește QEMU: compară bytes-ii instrucțiunilor cu originalul,
efectele debuggerului, hashurile segmentelor și toate mapările observate;
recompilează numai loaderul propriu pentru a-i verifica hashul și generează
`post-experiment-contract.json`. Nu au fost repetate regresiile extinse
CPU/Alpine/GPU și nu a fost modificat runtime-ul emulatorului.

Dovezi: `evidence\prototype-700-entry`, inclusiv `validation.json`,
`authorization.json`, launch, QMP, RSP, registre, trace și manifestul de hashuri.
