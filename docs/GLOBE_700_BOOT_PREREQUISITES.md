Globe 7.00 — relocări, memoria loaderului și dependențe după CPU init

16 noiembrie 2026. Continuare din `a9dd1bef99aca0d2f8501ba56a998da22337fc5f`,
pe `experimental/phase3-boot`. Am implementat relocarea verificată a datelor
declarate, validarea proprietății memoriei și parserul ABI SYSINIT recuperat din
codul original. Nu am lansat altă încercare Sony: **baseline-ul rămâne
15.806 + 18 + 18 = 15.842 instrucțiuni**, iar main init nu a revenit.

1. Cele 67.212 de relocări

Parserul propriu și pyelftools concordă pentru fiecare triplet
`r_offset/r_info/r_addend` din PT_DYNAMIC. Toate sunt `R_X86_64_RELATIVE`,
symbol=0. Clasificarea completă, recalculată din intervalele de bytes, este:

| Destinație | Număr | Stare în ELF |
| --- | ---: | --- |
| PT_LOAD 3, R-- | 12.513 | Bytes inițializați în fișier |
| PT_LOAD 4, RW- | 39.729 | Bytes inițializați în fișier |
| Zero-fill declarat | 0 | Nu există destinații RELA în această clasă |
| În afara PT_LOAD | 14.970 | Proprietar/alocare încă nejustificate |
| Total | **67.212** | Toate păstrate în audit |

Dintre cele 52.242 destinații acoperite, 49.290 conțin deja addendul în forma
de link, iar **2.952 conțin zero**. Formula RELATIVE este `B+A`, unde B este
biasul virtual explicit; plasarea fizică de laborator nu este B. La bias zero,
scrierea acelorași valori în primele 49.290 de câmpuri este idempotentă.
Celelalte 2.952 câmpuri trebuie populate într-o imagine de date relocată.
Această operație de loader nu schimbă instrucțiuni.
[Implementarea publică FreeBSD a formulei](https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/amd64/amd64/elf_machdep.c).

`ps5lab/elf_relocations.py` implementează planificarea și aplicarea tranzacțională
numai în copii private ale segmentelor declarate. Validează înainte de scriere:
tip/simbol, sursa, biasul, canonicitatea, limitele exacte, destinațiile duplicate
sau suprapuse, proprietarul și coliziunile cu alocările loaderului. Refuză
destinațiile executabile. Nu folosește valoarea flagului de acoperire din raport
ca substitut pentru verificarea intervalului efectiv de 8 bytes.

Modul implicit `complete` **refuză ELF-ul actual**, deoarece cele 14.970 de
destinații rămân externe. Numai modul explicit `declared-only-analysis` produce
copiile parțiale pentru verificare offline. Clasa nu are launcher QEMU și nu
prezintă aceste copii drept imagine completă sau compatibilă runtime.

Am serializat și recitit independent toate cele 52.242 de scrieri prin
înregistrările pyelftools, cu bias zero și cu bias ipotetic `200000`.
La bias zero se schimbă 23.563 bytes, exclusiv în câmpurile RELA: 7.701 în RO
și 15.862 în RW. Toți ceilalți bytes, inclusiv zero-fill, sunt identici.
Segmentul executabil are zero modificări. Fișierele derivate sunt numai în
`build/globe-boot-prerequisites/declared-relocated-*.bin`, cu lungimile exacte
PT_LOAD; nu au fost folosite în guest.

2. Structura celor 14.970 de destinații externe

Încep la `FFFFFFFF846D9BF8`, exact capătul declarat și valoarea returnată de
getterul original `80BCCC10`. Ultima scriere se termină la `84701870`.
Întregul set se descompune fără rest în **5.092 de înregistrări cu stride 32**:

| Câmp relativ | Constatare |
| --- | --- |
| `+0` | 4.786 pointeri spre cod; la 306 înregistrări nu există RELA pentru acest câmp |
| `+8` | 5.092 pointeri spre șiruri din RO |
| `+16` | 5.092 pointeri spre zona ulterioară `84701880…847537D0` |
| `+24` | Nu este furnizat de RELA; valoarea inițială rămâne necunoscută |

Sfârșitul dedus al directorului este `84701878`; cei opt bytes dintre ultima
scriere RELA și acest capăt reprezintă ultimul câmp scalar necunoscut.
În total, numai directorul are **43.184 bytes** care nu pot fi furnizați de
aceste relocări, fără a include obiectele indicate de pointerii `+16`.
306 câmpuri fără RELA nu sunt declarate automat zero.

4.359 din cele 4.786 situri de cod sunt CALL către aceeași rutină originală,
`FFFFFFFF809CC610`. Restul se decodează ca MOV, PUSH, INT3 și alte instrucțiuni;
nu le confundăm cu apeluri. Șirurile de format și contextul log/panic susțin
interpretarea unui director de situri diagnostice și a unor obiecte asociate.
Numele Sony, ABI-ul exact, câmpurile scalare, dimensiunea fiecărui obiect și
cine îl alocă nu sunt încă stabilite.

Scanarea întregului cod găsește o singură referință RIP-relative directă în
acest interval: LEA din getterul de capăt. Nu demonstrează absența acceselor
indirecte sau a unui consumator în loader. PT_DYNAMIC descrie tabela RELA,
hash/simboluri/șiruri, fără o alocare care să autorizeze acest director. Nu
există un PT_LOAD suplimentar care să îl dețină. PHDR-ul gol nu rezolvă problema.

Prin urmare, **zero dintre cele 14.970 de destinații au primit o alocare legitimă
demonstrată în această etapă**. Nu am extins BSS/PT_LOAD, inițializat obiectele
sau folosit kdata pentru a fabrica bytes lipsă. `external-records.json`
enumeră fiecare înregistrare, formatul, pointerii și opcode-ul de cod asociat.

3. ELF și kdata: ce concordă și ce nu

Inputurile rămân exact cele furnizate:

```text
ELF   8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e
kdata 9bdb92423d61aa436bceaada0646cfeedde9614f7c0fe2b2e2679f09c372ef7e
```

Am căutat în întregul kdata de 138.403.840 bytes pagini nenule unice, apoi
am verificat fiecare potrivire prin comparație integrală de bytes:

| Regiune ELF | Pagini identice unice | Ajustare a offsetului serializat |
| --- | ---: | ---: |
| PT_LOAD 3 | 2.401 | 0 |
| PT_LOAD 3 | 213 | -4096 |
| PT_LOAD 4 | 1.564 | -4096 |
| Total | **4.178** | Două relații de poziționare |

Discontinuitatea este în jurul paginii de link `FFFFFFFF8185F000`. Ea are
3.895 bytes nenuli și nu are o pagină aliniată identică în kdata. Pagina
următoare concordă la offset cu 4 KiB mai mic. Aceasta este o relație de conținut
și serializare; nu dovedește o hartă virtuală fizică continuă sau o pagină care
poate fi eliminată din ELF.

Aplicând numai această corespondență de poziții și comparând valorile pointerilor,
50.936 dintre cele 52.242 de destinații declarate conțin `addend+13C60000` în
kdata; 1.306 diferă. Biasul valorilor pointerilor și deplasarea offseturilor de
fișier sunt lucruri distincte. Nu transformăm comparația într-un checkpoint.

Tabela RELA completă, inclusiv înregistrările externe, este identică în kdata,
la offset `10`, pe 1.613.088 bytes. Aceasta explică de ce o căutare brută a
addendurilor găsește valori externe în kdata: sunt și **metadata sursă**, nu
dovada obiectelor de la destinație. Căutarea perechilor adiacente format/stocare,
la offseturi aliniate de 8 bytes și biasuri 0/13C60000, nu găsește înregistrările
inițializate ale directorului. Aceste două modele nu explică alocarea lui.

4. Handoff și proprietatea memoriei

`ownership-map.json` separă bytes ELF inițializați, zero-fill declarat,
spațiu necunoscut, rezervări fizice și alocările explicite de laborator.
O distincție importantă: în ultima pagină a segmentului există 1.032 bytes
după capătul ELF. **97 de destinații RELA externe încap în această pagină**, deja
mapată prin rotunjirea hardware. Acestea tot nu sunt deținute de ELF și nu sunt
autorizate pentru relocare. Restul carantinei rămâne nemapat în baseline.
Granularitatea paginii nu extinde `p_memsz`.
[Regulile ELF pentru segmente și zero-fill](https://gabi.xinuos.com/elf/07-pheader.html).

Am corectat o lacună reală în `build_efi`: anterior, două rezervări de loader
suprapuse puteau fi acceptate dacă aveau același tip EFI și aceleași atribute.
Acum validarea refuză coliziunea dintre proprietari chiar și pentru două
intervale LoaderData. Precedența rezervărilor față de E820 rămâne posibilă;
nu este confundată cu două alocări independente suprapuse.

`prepare_preload` verifică acum și proprietatea intervalelor virtuale/fizice,
conversiile în ambele sensuri, backing-ul rezervat, RAM real, PFN-urile și
coliziunile cu destinațiile RELA. Constructorul produce **exact același plan
și payload** ca baseline-ul: 15 descriptori EFI, 512 MiB RAM, preload separat,
stivă/DPCPU de câte 16 KiB. Nu a existat o coliziune în planul actual; am închis
o gaură de validare, fără a pretinde că am reparat un fault Sony observat.

| Element | Validat prin execuția originală existentă | Ce rămâne ales/sintetic |
| --- | --- | --- |
| PFN modulep / limita liberă | Deplasare, conversie și consumatori nativi | Plasarea efectivă a alocărilor |
| Scalarele joase | Aritmetică și ștergere native | Valorile de laborator, ABI-ul producătorului original |
| Preload | Căutare tip kernel și conversia MODINFO_ADDR | Lista pentru acest guest, environment gol |
| EFI | Layout confirmat static; E820 real măsurat | Descriptorii generați; VM nu i-a consumat încă în execuție |
| Stivă / DPCPU | Cereri și scrieri native verificate | Backing-ul rezervat de experiment |
| GDT / IDT / GS | Instalate de Sony în captura existentă | Starea inițială de tranziție a loaderului de laborator |

Separarea de destinațiile și adresele de pointer cunoscute nu stabilește
dimensiunile obiectelor externe necunoscute. Nu afirmăm că environment-ul gol
sau configurația de 512 MiB corespund configurației autentice de devkit.

5. Continuarea nativă după CPU init

Am recuperat 19 situri CALL în coada inițializării principale, după frontiera
blocată. Niciunul nu a fost executat în această etapă. Ordinea relevantă este:

| Sit / țintă | Dependență observabilă sau interpretare susținută |
| --- | --- |
| `80BC9B38 → 80A19E40` | Configurare cache, cu tunable `hw.clflush_disable`; comparație cu FreeBSD |
| `80BC9BA2…80BC9BF5` | TSS și MSR-urile standard EFER/LSTAR/CSTAR/STAR/SFMASK |
| `80BC9BF7 → 80BC9DD0` | Construirea hărții fizice; metadata și callbacks de platformă |
| `80BCA010 → 80AA3480` | Candidat pmap bootstrap, în interiorul rutinei de memorie |
| `80BC9D8C` | Revenirea normală a main init; încă neobservată |
| `804502A7 → 8074C060` | Walker SYSINIT, accesibil după revenirea main init |

Primul callback de memorie este citit din `FFFFFFFF82E58200` și apelat la
`80BC9E65`, după verificarea CFI originală. ELF-ul conține thunkul `804B6F60`,
care sare la **`80BC73D0`**. kdata conține același pointer după normalizarea
de comparație. Predicatul static CFI are baza `804B6DF0`, rezultat ROR=46 și
limită 64: pointerul satisface verificarea fără a o modifica.

Adaptorul caută tagul **9004 EFI**, apoi **9001 SMAP**, preferă EFI și îl
trimite consumatorului `80BCDE40`. Handoff-ul actual oferă 9004. Această
dependență de selecție/formatare este înțeleasă; conversia completă în intervale
VM și politica alocărilor mari nu au fost verificate prin execuție.

6. SYSINIT: ABI recuperat și verificator funcțional

Tabela este `FFFFFFFF81941F48…819451A0`, cu **1.611 pointeri**. Codul Sony
consumă descriptori de **40 bytes**, cu funcția/argumentul primar la `+8/+10`
și alternativ la `+18/+20`, în hex. Nu am importat structura FreeBSD de 24 bytes.
Mai întâi rulează predicatul original `80CC30F0`, cu EDI=16 și EDX=40, apoi
sortează și execută candidații acceptați. Rezultatul predicatului nu este
prezentat ca verificat în runtime și nu este ocolit.

`ps5lab/sony_sysinit.py` validează tabelul și selecția callbackului și reproduce
literal buclele de sortare prin schimb. Sortarea nativă poate modifica ordinea
elementelor cu chei egale; un Python stable sort nu ar fi echivalent.
351 descriptori au subsystem sub 2, iar 1.260 sunt candidați nedummy înaintea
filtrării. Cei 350 descriptori schimbați prin relocare aparțin subsystem 0:
walkerul actual îi sare. **Nu există 350 de callbackuri active reparate**, iar
callbackurile active erau deja valide structural înaintea acestei relocări.

Grupurile numerice sunt corelate, ca inferență, cu etapele publice FreeBSD:
VM 4 candidați, KMEM 478, run queue 2, create-init 2, interrupt 3, drivers 273,
configure 91, VFS 31, clocks 3, exec 11, root-conf 1, kthread-init 4.
Aceste numere nu sunt subsisteme inițializate și nu stabilesc toate muchiile
de dependență Sony. CSV-ul include adresa descriptorului, ambele stiluri de
callback, funcția, argumentul și rangul sortării nefiltrate.
[Comparația publică SYSINIT](https://github.com/freebsd/freebsd-src/blob/releng/9.3/sys/kern/init_main.c),
[etapele numerice FreeBSD](https://github.com/freebsd/freebsd-src/blob/releng/9.3/sys/sys/kernel.h).

Graful `postcpu-dependencies.mmd` separă A=CPU, B=relocări, C=loader,
D=platformă/dispozitive și E=filesystem/imagine de sistem. Include harta
fizică, pmap, revenirea main init, SYSINIT, VM/thread/scheduler, IRQ/timer/device,
root mount și primul proces. Starea fiecărui pas rămâne statică/neexecutată.

7. Prerechizitul primului proces

Callbackul create-init candidat `8074D1E0`, din SYSINIT 02500000, trece thunkul
original `804BC760 → 8074D3E0` către rutina de instalare a handlerului de thread.
Șirurile `cannot fork init`, `start_init`, `init_path` și `no init` coroborează
interpretarea. La `8074D773`, rutina init apelează codul de root mount.

Codul construiește condiționat următoarele căi:

```text
/mini-syscore-cronos.elf
/mini-syscore.elf:/orbis-itf-204.elf
/first_img_writer.elf
:/orbis_diag.elf
```

Există și lookup-ul nativ `init_path`; environment-ul experimentului este gol.
Niciunul dintre cele cinci basename-uri de mai sus nu apare printre cele
3.545 de fișiere extrase. Sunt prezente variante numite SceSysCore.elf,
inclusiv ELF-ul manu de 1.565.564 bytes. Disponibilitatea acestuia nu îl face
automat substitut pentru mini-syscore, nu rezolvă root mount și nu stabilește
configurația autentică a loaderului. Nu am modificat căile și nu am interpretat
imagini protejate pentru a pretinde că fișierele lipsesc și de acolo.

8. Rezultatul de inginerie și limitele lui

Sunt rezolvate independent: aplicarea/checking-ul RELATIVE pe toate datele
declarate, refuzul explicit al imaginii incomplete, verificarea coliziunilor
de proprietate inclusiv între tipuri EFI identice și ABI-ul parserului SYSINIT.
Sunt acum documentate concret structura suffixului extern, maparea neuniformă
ELF/kdata, calea callbackului EFI și lipsa inputurilor implicite mini-syscore.
Niciuna nu este prezentată ca boot nativ complet sau ca repararea MSR-urilor.

Blocajele rămase sunt contractul CPU privat, proprietatea/conținutul suffixului
extern, consumul real EFI/VM/pmap în configurația guest, politica de memorie
Sony, IRQ/timer/dispozitive și o imagine/configurație root/init coerentă.
Nu s-au schimbat originalele, kernelul guest, politica MSR, QEMU sau buildurile
istorice. Nu s-a pornit nicio nouă captură Sony și nu a fost suprapusă o
kernel-init sintetică peste rutina blocată.

**228 teste trecute, fără skip**, dintre care 17 noi. Sunt păstrate regresii
pentru bias și addend semnat, limite/canonicitate/overlap, zero-fill, imagine
incompletă, source imutabil, pointer conversions/PFN, backing RAM, rezervări
EFI de același tip și selecție/sortare SYSINIT. Windows-urile originale cheie
sunt confruntate cu GNU objdump. Baseline-ul de 15.842 este reverificat offline,
cu categoriile și cele trei faulturi păstrate separat. Main init nu a revenit;
niciun proces Sony/SceSysCore/VSH nu a pornit.

Cel mai valoros pas independent următor este **verificarea conversiei native
EFI în intervale fizice, pe calea `80BC73D0 → 80BCDE40 → 80BC88E0`, inclusiv
alinierea la pagini VM de 16 KiB și protejarea rezervărilor în cei 512 MiB reali**.
Acesta pregătește intrările concrete pentru `80BC9DD0` și pmap, fără să ceară
ocolirea MSR-ului. Validarea unui allocator host nu va fi confundată cu
inițializarea VM a kernelului Sony.

Reproducere offline și teste:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/analyze-globe-boot-memory.py
python scripts/analyze-globe-postcpu.py
$env:PS5LAB_QEMU='build/globe-lbr\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts/record-globe-boot-prerequisites.py
```

`evidence/globe700-boot-prerequisites` conține inventarul RELA comprimat,
ownership map, analiza kdata, descriptorii externi, SYSINIT JSON/CSV, graful,
assembly-ul, cerințele de userspace, teste, conservare și manifest. Sursele
publice cache și imaginile derivate rămân în research/build, cu hash-uri în
rapoarte. Commitul local se găsește cu
`git log -1 --format='%H %s' -- docs/GLOBE_700_BOOT_PREREQUISITES.md`.
`main` rămâne `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`; fără push.
