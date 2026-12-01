# Globe 7.00: contract EFI, ownership fizic și prerechizite VM

Harta experimentală de 512 MiB trece verificarea independentă a descriptorilor,
a rezervărilor și a paginilor întregi de 16 KiB. Nu este demonstrat că întregul
VM Sony poate inițializa această configurație: rutinele analizate se află după
frontiera CPU blocată, iar ajustările de platformă au cerințe încă nerezolvate.
Payload-ul de handoff și cei 15 descriptori existenți sunt identici cu baza
`d99a8f6d062a258cde55e441060f1c15895a4437`. Modificarea loaderului adaugă
validare înainte de folosirea acestora; nu schimbă adrese sau bytes Sony.

Adresele de cod/globale de mai jos au prefixul `FFFFFFFF`, dacă sunt scrise
cu opt cifre. Toate intervalele sunt **[start,end)**. Dovezile se află în
`evidence/globe700-efi-vm/`, cu SHA-256 în `manifest.json`.

1. **Fluxul nativ verificat static.**

   `80BC9DD0` zeroizează două buffere locale de 240 bytes și două indexuri
   `int32`. Apelul indirect de la `80BC9E65` folosește slotul `82E58200`:
   thunk-ul `804B6F60` sare la `80BC73D0`. Acest callback primește în
   `RDI` handle-ul preload, în `RSI` bufferul de intervale, în `RDX`
   adresa indexului. Folosirea registrelor corespunde ABI SysV AMD64.

   Adapterul caută tagurile `9004` (EFI) și `9001` (SMAP). Dacă ambele
   există, alege EFI. Apelul `80BC741E -> 80BCDE40` convertește EFI;
   acesta apelează `80BC88E0` la `80BCDED3`. Ramura SMAP apelează direct
   `80BC88E0` la `80BC7489`. Absența ambelor taguri ajunge la diagnostic
   fatal/`UD2`. Nu există o conversie intermediară într-un nou buffer SMAP
   în ramura EFI: cele două intrări produc perechi comune base/end.

   `native-contract.json` verifică țintele transferurilor pe bytes originali.
   `disassembly-windows.json` verifică acordul Capstone/objdump pentru bytes
   și limitele instrucțiunilor din 16 ferestre. O fereastră poate include
   padding și funcții vecine; inventarul RIP nu afirmă că toate sunt accesibile.

2. **Structurile recuperate.**

   | Structură | Câmpuri confirmate prin instrucțiuni |
   |---|---|
   | Header EFI Globe | `+0`: map size u64; `+8`: stride u64; descriptori la `+20h` |
   | Descriptor EFI | `+0`: type u32; `+8`: physical u64; `+18h`: NumberOfPages u64; `+20h`: attributes u64 |
   | Câmp EFI nefolosit aici | virtual la `+10h`; versiunea headerului nu este verificată de această rutină |
   | SMAP | înregistrare de 20 bytes: base u64 `+0`, lungime bytes u64 `+8`, type u32 `+10h`; lungime totală u32 la payload-4 |
   | Harta fizică intermediară | perechi u64 `[base,end)`, index int32 la următoarea pereche goală; apelantul scade 2 pentru ultimul început valid |
   | Auxiliar ACPI | perechi base/lungime în bytes la `841BEEF0`; lungimea nu este end |
   | Hărți VM | perechi base/end terminate prin end zero; `844807F0`, `844808F0`, `844809F0` au roluri distincte |

   Masca `0x9E` de la `80BCDFA4` acceptă tipurile EFI 1, 2, 3, 4 și 7.
   Masca `0x600` trimite tipurile 9 și 10 în auxiliarul ACPI; celelalte
   tipuri sunt ignorate pentru RAM. Atributele sunt folosite la diagnostic,
   nu filtrează acceptarea în această rutină. Numărul de bytes este
   `NumberOfPages << 12`. Aceasta corespunde unității EFI de 4 KiB din
   [specificația UEFI](https://uefi.org/specs/UEFI/2.10_A/07_Services_Boot_Services.html).

   Sunt acceptate cel mult nouă intrări ACPI fără calea fatală: după scrierea
   celei de-a zecea, codul raportează eroare. Inserarea suportă 14 intervale
   distincte și păstrează o pereche goală. A cincisprezecea modifică indexul
   la 30 și returnează zero înainte de scriere. Lungimea zero produce succes
   fără inserare. O suprapunere poate fi ignorată cu rezultat de succes.
   Adiacența este tratată înaintea extinderii spre stânga, deci un interval
   care unește doi vecini poate lăsa două perechi adiacente.

   Diviziunea size/stride și `base + (pages<<12)` nu au verificări native
   suficiente pentru rest, depășire sau trunchiere. Noua validare refuză
   aceste cazuri, descriptorii cu zero pagini și orice suprapunere.

3. **16 KiB este confirmat în cod, conversia completă rămâne neexecutată.**

   `80BCA568` aplică masca `~0x3FFF` sfârșitului, cu limită suplimentară
   `max_pfn << 14`. `80BCA588..592` calculează începutul cu `+0x3FFF`
   și aceeași mască. `80BCA7A5` avansează cu `0x4000`. `80BC9F52`,
   `80BCAA65/69` și consumatorul `80D3458D` folosesc `>>14`.
   `80D33FFE..4003` stabilește valoarea implicită `0x4000` la `83E09468`.

   Pentru un interval valid neînfășurat `[a,b)`, pagina VM poate exista
   numai în `[ceil(a/16384)*16384, floor(b/16384)*16384)`. Dacă începutul
   ajunge la sau peste sfârșit, rezultatul este gol. Limita exactă
   `0x20000000` rămâne exclusivă; nu apare o pagină după RAM.

   Verificatorul unește doar fragmente libere adiacente înainte de rotunjire.
   Orice byte rezervat într-o pagină VM o exclude integral. Nu unește
   rezervări cu memorie convențională. Astfel sunt reținute 12 KiB din
   fragmentul liber de după loader și 8 KiB de după DPCPU: total 20 KiB.
   `[1454C000,14550000)` conține atât DPCPU, cât și bytes EFI convenționali;
   întreaga pagină este exclusă din vederea conservatoare.

   Obiectele inițiale stack/DPCPU au lungimi de 16 KiB și începuturi aliniate
   la 4 KiB. Codul bootstrap folosește PFN-uri `>>12`, apoi adaugă lungimile
   native. Nu am găsit o cerință demonstrată ca fiecare asemenea obiect să
   înceapă la un multiplu de 16 KiB în această fază. Excluderea kernelului
   compară începutul paginii cu `[kernel_start, post_pmap_free_end)` la
   `80BCA5C7/5CC`; ultimul end se poate schimba în pmap bootstrap.

   Pagina hardware x86 rămâne de 4 KiB în tabelele laboratorului. Vederea
   VM de 16 KiB nu dovedește un direct-map nativ instalat. Traducerea curentă
   verificată este `VA=FFFFFFFF80000000+PA-0FDF0000`; selectorul/window și
   delta sunt alegeri explicite de laborator. `80AA3480` construiește starea
   pmap nativă și scrie CR3 la `80AA44AC`; această etapă nu a fost executată.

4. **Intervalele exacte.**

   | Rol | Interval fizic |
   |---|---|
   | Rezervare joasă BIOS/Multiboot/scalari/stack laborator | `[00000000,00100000)` |
   | Loader compilat din surse | `[00100000,00101000)` |
   | EFI convențional | `[00101000,00200000)` |
   | Capacitate rezervată pentru page tables | `[00200000,00240000)` |
   | EFI convențional | `[00240000,10000000)` |
   | Footprint EFI al kernelului | `[10000000,144CA000)` |
   | Ultimul byte ELF este înainte de | `144C9BF8` |
   | Slack hardware necunoscut, mapat | `[144C9BF8,144CA000)` |
   | Carantină disputată nemapată | `[144CA000,14544000)` |
   | Environment | `[14544000,14545000)` |
   | Preload | `[14545000,14546000)` |
   | Stack nativ solicitat | `[14546000,1454A000)` |
   | DPCPU derivat din template | `[1454A000,1454E000)` |
   | EFI convențional | `[1454E000,1FFE0000)` |
   | Firmware E820 rezervat | `[1FFE0000,20000000)` |
   | IOAPIC, EFI MMIO | `[FEC00000,FEC01000)` |
   | HPET, EFI MMIO | `[FED00000,FED01000)` |
   | APIC/MSI, EFI MMIO | `[FEE00000,FEF00000)` |
   | E820 rezervat BIOS înalt | `[FFFC0000,100000000)` |
   | E820 rezervat înalt | `[FD00000000,10000000000)` |

   HPET este observat în FlatView doar până la `FED00400`; restul paginii
   EFI este padding rezervat, fără dovadă de MMIO implementat. Rezervările
   joase nu afirmă că fiecare byte are backing RAM utilizabil. Verificatorul
   distinge explicit E820 RAM, ROM, MMIO, rezervări și găuri fără mapping.

   Inserarea nativă EFI, modelată static, produce **două** intervale RAM:
   `[00100000,144CA000)` și `[14544000,1FFE0000)`. Acestea includ LoaderData.
   Ele nu sunt harta finală alocabilă: pmap, kernelul și alte rezervări se
   exclud ulterior.

   Vederea conservatoare după rezervările curente conține:

   | Interval VM candidat | Pagini întregi de 16 KiB |
   |---|---:|
   | `[00104000,00200000)` | 63 |
   | `[00240000,10000000)` | 16.240 |
   | `[14550000,1FFE0000)` | 11.940 |
   | Total | **28.243** |

   Totalul este 462.733.312 bytes. Lista completă cu proveniență pe fiecare
   interval este în `physical-intervals.md` și `ownership.json`; vederea
   pe pagini, inclusiv paginile mixte, este în `vm-pages.md`.

5. **Defecte constatate și limite ale rezultatului.**

   Niciun descriptor existent nu anunță RAM în afara E820 utilizabil și
   FlatView RAM inscriptibil. Toți cei 15 descriptori au tip, bază, număr
   de pagini, atribute și limite compatibile cu planul capturat. Nu am
   identificat o corecție justificată a adreselor sau dimensiunilor existente.

   Limitele native insuficient validate sunt reale pentru intrări viitoare:
   capacitate, suprapuneri ignorate, număr de descriptori trunchiat, end
   înfășurat și pagini nule. Loaderul verifică acum independent contractul
   EFI înainte să construiască preload. Respingerea existentă a alocărilor
   suprapuse de același tip este păstrată.

   Compatibilitatea VM completă a celor 512 MiB este încă nedemonstrată.
   La `80BCE39E`, o ramură condiționată cere `16 GiB - offset`, unde offset
   poate fi 0 sau 2 GiB. Nici 14, nici 16 GiB nu încap în această hartă.
   Alegerea ramurii depinde de interogări de platformă nevalidate aici;
   aceasta este o dependență potențial blocantă, nu o alocare executată.
   În plus, `80BCAADF -> 80DC22C0` ajunge la `VMMCALL` cu `EAX=1Fh`
   (`80DC22C9`). Contractul gazdă/platformă al acestui apel este necunoscut.

6. **Implementare și prerechizit VM suplimentar.**

   `ps5lab/efi_vm.py` parsează independent bytes E820/EFI/preload, reconstruiește
   FlatView, verifică alocările și PT_LOAD, păstrează proveniența, produce
   vederea VM și modelează inserarea nativă. Nu importă builderul EFI sau
   parserul metadata existent. `globe_preload.py` adaugă numai apelul la noua
   validare. Cei trei scripturi analyze/verify/probe sunt offline față de Sony.

   Ca prerechizit suplimentar, allocatorul de probă folosește formula de
   high-end carve de la `80BC8A80..8A8C`: `align_down(end-size,alignment)`.
   Păstrează fragmentele rămase și padding-ul, refuză overflow și lipsa unui
   interval potrivit. Nu scrie în memoria guestului.

   `vm_metadata_dry_run` separă două costuri confirmate în `80D34040`:
   bitmap-ul folosește PFN-ul maxim al hărții dump de la `844809F0`
   (`80D34486..497`), iar numărul de recorduri folosește paginile din harta
   `844807F0` (`80D34580..5A5`). Recordul are pas `0x78`/120 bytes,
   confirmat și de iterarea la `80D346F7`. Structura completă a recordului
   nu este recuperată; scrierea offsetului `68h` cu `0Bh` este vizibilă.

   Cu vederea conservatoare folosită explicit ca intrare pentru ambele hărți,
   bitmap-ul cere 16.384 bytes; recordurile cer 3.389.160 bytes, rotunjite la
   3.391.488 bytes. Cele două costuri încap în cel mai mare interval fără
   atingerea rezervărilor: bitmap `[0FFFC000,10000000)`, recorduri
   `[0FCC0000,0FFFC000)`. Total 3.407.872 bytes. Acesta este un calcul parțial
   de fezabilitate, fără alocare angajată: boot pages, msgbuf, pmap și alte
   structuri native pot consuma memorie suplimentară înaintea acestor costuri.
   Codul nativ avansează și cursorul virtual cu o pagină la `80D345A9`.

7. **Rezultatele verificării ownership.**

   Toate cele 14.970 destinații RELA externe rămân în zone necunoscute.
   Slack-ul ultimei pagini hardware nu devine ownership ELF. Tabelele sunt
   recompilate offline din sursa loaderului, cu hash identic celui istoric.
   Un walker independent verifică toate cele 17.614 pagini existente și
   permisiunile efective W/X. Cele 10 pagini noi corespund exact celor patru
   alocări. Cele 122 de pagini din carantina explicit nemapată rămân absente.
   Dimensiunea tabelelor este 167.936 bytes, sub capacitatea de 262.144 bytes.

   Datele originale PT_LOAD, kdata, toate dovezile istorice urmărite de Git,
   binarele QEMU și sursele QEMU verificate sunt păstrate. `preservation.json.gz`
   conține verificarea fiecărui fișier istoric; `validation.json` conține totalul.

8. **Dependențe VM și SYSINIT.**

   | RIP/global | Rol confirmat static / limită |
   |---|---|
   | `80BCA004 -> 80BCE130` | ajustări de platformă, inclusiv high-end carve condiționat |
   | `80BCA010 -> 80AA3480` | pmap bootstrap, mută cursorul free-end și ulterior CR3 |
   | `80BCA0BF -> 80BCE540` | rezervări/date de platformă; indexare cu pas 96 bytes la `80BCECA4` |
   | `844A6B88` | PFN fizic superior, scris la `80BC9F56`, actualizat și mai târziu |
   | `8446CF80` / `8446CF70` | intervalele fizice și indexul lor |
   | `8446BE48` / `8446BE70` | sume de bytes pentru cele două hărți intermediare |
   | `844807F0` | harta phys_avail-like, consumată de startup |
   | `844808F0` | hartă suplimentară folosită la alegerea intervalului de startup |
   | `844809F0` | hartă dump-like, folosită pentru bitmap |
   | `842C0380` | contor incrementat pentru pagini de 16 KiB acceptate |
   | `8462E140` | baza virtuală a array-ului de recorduri VM |
   | `809C9000` | SYSINIT ordinal 956, subsystem `01000000`, order 0; apelează `80D33FF0` și `80D34040` |
   | `80D34040 -> 80814220` la `80D346AC` | candidat înregistrare segmente fizice; denumirea semantică este inferată |
   | `80D39FF0` | SYSINIT ordinal 1441, order 1; alocare cu dimensiune `78h` |
   | `8062F730` | SYSINIT ordinal 245, order 2; callback gol, nu este dovadă de inițializare VM |
   | `80BCF610` | SYSINIT ordinal 1244, order `0FFFFFFF`; consumă starea de platformă `8446BE30`/`8446D070` |

   Structura SYSINIT de 40 bytes și rezolvările thunk sunt cele păstrate din
   auditul anterior. Etichetele SI_SUB sunt comparații cu header public, nu
   simboluri Sony recuperate. `dependencies.mmd` și `native-contract.json`
   leagă RIP-urile și câmpurile de dovezile lor.

   Calculele EFI/ownership/metadata pot fi verificate independent de MSR-urile
   private. Executarea lor în secvența Sony depinde în continuare de contractul
   CPU autentic, pmap, rezervările platformei și apelul VMMCALL. Ulterior,
   VM/KMEM, schedulerul, rootfs și executabilele init rămân necesare. Auditul
   anterior nu găsește imaginile init implicite în fișierele extrase; harta
   corectă de RAM nu furnizează aceste fișiere sau un root montat.

9. **Execuție Sony.**

   Nu s-a efectuat o nouă tentativă Sony și nu s-au modificat MSR-uri sau
   mecanisme de excepție. Captura istorică este reverificată offline:
   15.806 instrucțiuni de inițializare + 18 în primul handler + 18 în handlerul
   imbricat = **15.842**. `80BC9030` nu a returnat. VM-ul nativ analizat aici
   și primul userspace Sony nu au fost executate cu succes.

   Singura execuție nouă este programul x86-64 propriu, neprivilegiat,
   `efi-vm-math.c/.asm`: 15 vectori pentru shift12, mască16K, carry/overflow,
   limita RAM și filtrarea tipurilor. Rezultatele sunt comparate cu aritmetică
   Python fără trunchiere implicită. Acesta nu rulează bytes Sony și nu adaugă
   instrucțiuni la milestone-ul Sony.

10. **Validare și reproducere.**

    Suita completă: **263 teste, fără skip**, dintre care 35 noi. Acoperă
    limita exactă de 512 MiB, aliniere, pagini mixte, vecini, suprapuneri de
    același tip și tipuri diferite, găuri, overflow, MMIO, ownership și
    carantină, PFN/câmpuri preload, alias stack/DPCPU, capacitate nativă,
    costuri metadata și păstrarea mappingurilor/permisiunilor anterioare.

    Comenzi din `<repo>`, cu pachetele deja existente din venv-ul de analiză:

    ```powershell
    $env:PYTHONPATH='<venv>/Lib/site-packages'
    $env:PS5LAB_QEMU='build/globe-lbr\qemu-system-x86_64.exe'
    python scripts/analyze-globe-efi-vm.py
    python scripts/verify-globe-efi-vm.py
    python scripts/probe-globe-vm-arithmetic.py
    python -m unittest discover -s tests -v *> evidence/globe700-efi-vm/tests.log
    python scripts/record-globe-efi-vm.py
    ```

    Sursele publice sunt doar suport de comparație: pagina UEFI citată și
    `research/globe700-efi-vm-public/freebsd-vm_page.c`, fixat la commitul
    FreeBSD `34caa842a49c9d6902bb50ad7b93e8e32f5044af`. Proveniența și hash-ul
    sunt în `public-sources.json`. Regulile Sony sunt susținute de ELF-ul
    original; nu am înlocuit instrucțiuni Sony cu implementarea FreeBSD.

    Branch: `experimental/phase3-boot`. Commitul local care introduce acest
    raport și manifestul este identificabil cu
    `git log -1 --format=fuller -- docs/GLOBE_700_EFI_VM.md`. `main` rămâne
    `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Nu s-a făcut push.
