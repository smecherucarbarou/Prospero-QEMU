# Globe 7.00: producătorul inițial și pmap-ul recuperat

Producătorul original MPBS și contractul de intrare rămân necunoscute. Am
recuperat însă din kdata un candidat coerent pentru **pmap-ul runtime original**,
verificat prin toate cele 4.178 de ancore ELF–kdata și două implementări de walk.
Acesta este progres de reconstrucție offline, fără o nouă execuție Sony.

1. **Git și conservare.** Punct de plecare `61b01d24084d8a7b9f1752336402082283f1611f`,
   branch `experimental/phase3-boot`; `main` rămâne
   `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.
   Cele cinci JSON-uri brute deja untracked sunt păstrate. Schimbările sunt
   adăugiri locale; niciun push. Commit-ul rezultat este indicat în răspunsul final.
2. **Artefacte.** Inventarul existent cu 3.545 de fișiere a fost verificat prin
   dimensiune/mtime, cu SHA-urile existente reutilizate explicit. Căutarea a citit
   și verificat SHA pentru 654 ELF-uri plaintext, 732.877.507 bytes. Sunt inspectate
   ambele NAND-uri și 15 componente existente cu etichete boot/security/peripheral
   din 10.60/4.03. Kdata, preload, EFI, capturile și inventarele istorice sunt
   referențiate. Proveniența de achiziție și semnăturile materialului furnizat de
   utilizator nu sunt autentificate; etichetele de versiune nu dovedesc o filiație.
3. **Producător MPBS.** Negăsit în acoperirea declarată. Singurul `MPBS` din ELF-uri
   este imediatul comparației din kernel. Singurul qword egal cu entry-ul este
   câmpul ELF entry. Cele patru potriviri `4c bf 09 00` sunt două citiri/clear-uri
   kernel și două deplasamente relative incidente. Alte constante/offset-uri nu
   demonstrează provisioning sau o cale către handoff. Absența pattern-urilor nu
   exclude construire indirectă, compresie sau protecție.
4. **Conținut inițial.** Necunoscut. Kdata conține valori cache diferite de zero,
   inclusiv pentru `+0x6e0`, dar setter-ul `FFFFFFFF808C4514` poate modifica acel
   cache. Nu există un checkpoint de provisioning. Căutarea qword-urilor pentru
   baza literală și baza runtime în kdata nu găsește un pointer salvat; aceasta
   nu exclude adrese calculate în registre.
5. **Paging original recuperat.** Preload-ul și toate ancorele susțin bias-ul
   `0x13c60000`, kernel PA candidat `0x13e70000`, kdata PA candidat `0x14ad0000`.
   Discontinuitatea serializării omite pagina PA `0x154bf000..0x154c0000`.
   Proiecția se oprește la bytes existenți și nu umple golurile. Preload-ul
   original corespunde independent PA `0x1833b000`; environment/free sunt
   `0x1833a000`/`0x1833c000`. Extinderea coordonatelor dincolo de ancore este o
   inferență coroborată de preload și page tables, nu proveniență autentificată.
   Globalul link `FFFFFFFF844177B0` conține candidatul root PA `0x18351000`.
   Trei PML4E sunt prezente: 258 recursive, 467 DMAP, 511 kernel.
   Indicii DMAP 467/56 dau `FFFFE98E00000000`. Ambele walks traduc
   `FFFFE98E0009B6C4` în PA `0x9b6c4`, prin pagini de 4 KiB, supervisor/RW/NX.
   A doua pagină se traduce de asemenea; **conținutul ambelor pagini fizice
   `9b000`/`9c000` lipsește** din captură. Rezervarea EFI originală tip 0
   `70000..a0000` le cuprinde, dar nu identifică producătorul sau proprietarul.
   Nu sunt capturate CR3 activ, CR0/CR4/EFER/CPUID originale, PAT/MTRR sau TLB.
   Contextul long-mode/NXE folosit la decodare este explicit ipotetic; adresele
   verificate coincid la MAXPHYADDR 40 și 52. Niciuna dintre cele 27 de rădăcini
   candidate cu mapping kernel coerent nu mapează literalul timpuriu
   `FFFF80000009B6C4`; căutarea nu pretinde să acopere toate rădăcinile posibile.
6. **Diferențe loader.** Verificatorul găsește 6 precondiții satisfăcute, o
   nepotrivire și 5 obligații de evidență necunoscute. Nepotrivirea demonstrată
   rămâne citirea de 8 bytes la `FFFFFFFF808C483F`: PML4[256] la PA `200800` este
   zero. JSON-ul și raportul indică exact funcțiile generatoare și liniile sursă.
   Lipsa dovezilor despre producer/owner/contents/entry-root/relocări nu este
   transformată în cinci buguri ABI. Cauzele A/B/D/E rămân nedecise; nu există
   dovadă că am sărit un producător Sony anterior (C). Walk-ul prezice lipsa
   traducerii; captura s-a oprit voluntar, fără un #PF Sony la frontieră.
7. **Schema MPBS.** JSON-ul exportă offset, extent, lățime scalară versus bulk
   copy, RIP, destinație cache, eventual writer, fază și necunoscute. Extentul
   observat este minimum `0x115c`, nu dimensiunea completă. Copia `+0x744/0x800`
   rămâne opacă, cu destinație RDI; semantica CPU/platform/hypervisor/diagnostic
   nu este demonstrată. Consumer-ul principal are accesări pre-pmap până la
   `+0xf7c`; faza caller-ilor copiei opace și verificării signature/+1154 nu este
   stabilită. Schema nu impune automat toate câmpurile și a doua pagină înainte
   de pmap; se păstrează condițiile de control flow.
8. **Producători și ordine.** Bytes originali și REA/Ghidra confirmă store-ul
   root-ului la `FFFFFFFF80AA395D`, load-ul la `80AA44A5`, `mov cr3,rdx` la
   `80AA44AC`. Apelul MPBS `80BC9FDE` precede apelul pmap `80BCA010`.
   Pmap-ul târziu produce indicii DMAP. Rădăcina runtime nu poate fi promovată
   la intrare: îi lipsește PML4[256], iar indicii timpurii observați sunt zero.
   Graful JSON/Mermaid indică separat muchiile originale, inferate și necunoscute.
9. **Cod implementat.** `ps5lab/capture_projection.py` refuză gaps și proiecții
   suprapuse; `scripts/recover-original-pmap.py` verifică toate ancorele și
   reconstrucția de mai sus. `ps5lab/boot_contract.py` compară predicate cu fază
   și clasificare, detectează contradicții și refuză folosirea stării târzii la
   intrare. `scripts/check-boot-contract.py` exportă raport, schemă și graf;
   acceptă și `--requirements FILE --observations FILE --output DIRECTORY`.
   Minimele și măștile compatibile nu sunt raportate fals ca contradicții.
10. **Fix și execuție nouă.** Niciun fix autentic justificat; niciun nou run Sony.
    Nu sunt schimbate loaderul, opcodes Sony, registre, bytes MPBS, hărți guest,
    relocări, MSR-uri sau QEMU. REA/Ghidra existente au fost reutilizate.
11. **Numărători independente.** Revalidarea offline: experimental 17.280,
    cu 68 evenimente REP parțiale excluse; strict 15.806 + 18 + 18 = 15.842.
    Prefixul comun nu se adună între configurații. Cele 36 de instrucțiuni de
    handler sunt în configurația strictă, nu progres experimental suplimentar.
12. **Rutine Sony.** Nicio rutină nouă finalizată. Rămân confirmate anterior
    CPU init, cache init, conversia EFI și callback-ul EFI/SMAP în experiment.
13. **Main init.** Nu a revenit.
14. **Userspace Sony.** Niciun proces autentic pornit.
15. **Dovada lipsă exactă.** Este necesară o legătură demonstrabilă din producătorul
    pre-entry către CR3/tabelele timpurii și către bytes/proprietarul MPBS în acea
    fază. O captură runtime cu alt direct-map nu înlocuiește acest lucru.
    Sufixul extern cu 14.970 destinații de relocare rămâne fără ownership rezolvat
    și nemapat. Nu sunt necesare alte rulări identice ale consumer-ului blocat.
16. **Verificări și evidențe.** 328/328 teste Python, inclusiv 24 noi pentru inputs
    incomplete/contradictorii, faze, necunoscute și gaps. Regresii MSR strict și
    opt-in, SMP, CPL, reset și migrare: PASS, fără bytes Sony încărcați. Opt outputs
    ale checker-ului sunt identice byte cu byte la rulări consecutive. Cele 4.178
    de ancore au fost reverificate integral. Limitarea probei paging istorice
    rămâne: 10/11 cazuri exacte; RSVD #PF are codul 9 în referința Intel, 8 în
    TCG observat. Nu este ascunsă și nu a fost „corectată” pe presupuneri Sony.

Comparația publică are limite precise: [FreeBSD locore releng/11.0](https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/amd64/amd64/locore.S)
documentează long mode și argumentele de stack ca model public; nu dovedește ABI-ul
Sony. AMD APM vol.2 rev.3.39, capitolul 5 (textul deja arhivat local), și
`third_party/qemu/target/i386/tcg/system/excp_helper.c:148` susțin regulile generice
de walk/permisiuni, nu ownership MPBS. Descrierile EFI sunt interpretate conform
[UEFI, GetMemoryMap](https://uefi.org/specs/UEFI/2.10_A/07_Services_Boot_Services.html);
un tip rezervat nu dezvăluie conținutul sau identitatea producătorului.

Evidențele acestei iterații sunt în `evidence/globe700-boot-contract/`:
`original-pmap.json`, `producer-search.json`, `artifact-inventory.json.gz`,
`comparison.md/json`, `mpbs-schema.json`, `dependency-graph.json/mmd`,
`baseline-replay.json`, `python-tests.log`, `cpu-runtime/runtime-suite.json`,
`preservation.json`, `manifest.json`.

Reproducere offline în PowerShell:

```powershell
python scripts/inventory-boot-producers.py
python scripts/recover-original-pmap.py
python scripts/check-boot-contract.py
$env:PS5LAB_QEMU='build/globe-sony-msr\qemu-system-x86_64.exe'
$env:PYTHONPATH='<venv>/Lib/site-packages'
python -m unittest discover -s tests -v
python scripts/record-boot-contract.py
```

Inventarul brut mare este păstrat local și versionat comprimat determinist;
firmware-ul original, kdata și executabilele QEMU nu sunt duplicate în Git.
