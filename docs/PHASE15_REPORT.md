# Faza 15 — firmware 10.60: extragere reală, boot încă nejustificat

**Inputul conține mai mult decât un header PUP decriptat: au fost extrase două
filesystemuri exFAT și mii de fișiere reale. Totuși, nu a fost identificat un
kernel principal Sony în clar, un loader utilizabil sau un contract autentic
de entry. Verdictul de execuție este NO-GO.**

Lucrat în aceeași conversație și în `<repo>`, pe `experimental/phase3-boot`,
de la `5e8bc392a904edd56c15fc7bc87727475655e7c8`, la 15 noiembrie 2026.
Commitul final este indicat în răspuns și prin
`git log -1 --format=%H -- docs/PHASE15_REPORT.md`. Nu s-a făcut push.

## 1. Input exact, format și proveniență

| Proprietate | Constatare |
| --- | --- |
| Fișier folosit | `firmware\1060\PS5UPDATE1.PUP.dec` |
| Dimensiune | **1.319.685.213 octeți** |
| SHA-256 înainte/după | `6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87` |
| Magic | `54 14 f5 ee`, little-endian `0xeef51454` |
| Format observat | PUP intern, cu header extins și tabelă de segmente accesibile; nu SLB2 exterior |
| Header / hash part | 1.488 / 3.648 bytes; span total `0x1410` |
| Descriptoruri | 34 × 32 bytes la offset `0x20` |
| Dimensiune declarată | Egală exact cu dimensiunea fișierului |
| Versiune internă | release `0x10600006`, `releases/10.60`, build `cex`, în două index.dat |
| Prefix metadata XML | `25.01` |

Originalul nu a fost redenumit, mutat, suprascris sau redescărcat. SHA-256,
dimensiunea și timpul de modificare rămân identice pe parcursul analizei.
Extensia `.dec` nu a fost folosită ca dovadă a decriptării componentelor interne.

**Validitate structurală confirmată în limitele parserelor; autenticitate
criptografică Sony neconfirmată.** Fișierul a fost furnizat explicit de utilizator
pentru această analiză. Nu avem transcriptul achiziției/transformării anterioare
sau o legare verificată prin semnături la update-ul original Sony.

XML-ul Sony deja arhivat identifică update-ul original 10.60.00.00, label
`25.01-10.60.00.06-00.00.00.0.1`, cu 1.319.686.656 bytes și SHA-256
`9a3d95a30af44b01b93649424da0f33999223571e5b5fb124b7f17e07bc70a28`.
Acesta nu este hashul fișierului `.dec` transformat. Metadata externă coroborează
versiunea internă; nu certifică singură autenticitatea inputului transformat.
Nu a fost descărcat un alt firmware pentru comparație.

## 2. Ce este efectiv accesibil

Am implementat independent citirea descriptorilor PUP, copierea sigură a
intervalelor, expandarea zlib/blocurilor, citirea SLB2, ZIP și exFAT, plus
analiza headerelor SELF și ELF32/64. Nu am compilat/rulat unelte de decriptare
publice și nu am invocat servicii privilegiate.

**8.050 fișiere**, **4.947.760.653 octeți** materializați în
`research\firmware-1060`, cu proveniență și SHA-256 individuale.
Totalul include părinți, fluxuri stocate și conținutul lor; nu reprezintă 4,95 GB
de memorie Sony unică sau un kernel mai complet.

| Nivel | Ce s-a verificat | Limită |
| --- | --- | --- |
| PUP | Header, dimensiune, 34 intervale, tabele de blocuri, bounds | Semnături Sony neautentificate |
| Compresie | 2.612 fluxuri zlib cu EOF/checksum/lungime exacte | Decompresia nu este decriptare |
| SLB2 | 11 containere, directoare și intervale extrase | Payloaduri interne opace unde formatul nu este cunoscut |
| ZIP/JAR | 5 arhive, membri extrași cu CRC și căi validate | Nicio clasă Java sau alt executabil nu a fost rulat |
| exFAT | 671 fișiere system_b și 2.502 system_ex_b, FAT/bitmap/extents/checksumuri | Nu este export de RAM sau contract de boot |
| SELF | 645 headere: 644 x86-64 și unul ARM32 | Toate declară segmente criptate; nu s-a produs ELF în clar |

Volumele exFAT sunt mai scurte decât volumele lor logice declarate: 392.167.424
din 671.088.640 bytes, respectiv 1.465.778.176 din 1.610.612.736. Bitmapurile
arată că **toate clusterele alocate sunt prezente**. Cozile nealocate absente
nu au fost umplute cu zero. Nu am montat sau executat imaginile.

Flagurile originale din PUP pot persista după transformarea anterioară a
fișierului; nu le-am folosit singure pentru a declara datele criptate. Am
validat conținutul real accesibil. În SELF, metadata clară și flagurile de
payload protejat rămân separate de ideea unui executabil complet decriptat.

## 3. Kernel, loader și componente de sistem

Componenta etichetată public `kernel.bin` este segmentul ID `0x5`,
30.769.152 bytes, SHA-256
`d8d505a12a440f43616d0c5251f2d2886d89834b4d6a62c15b3e386ab9b544fd`.
Este opacă: nu are header ELF/SELF verificabil, entry sau PT_LOAD identificate.
Scanarea completă nu găsește magic ELF/SELF/SLB2. Numele și lipsa magicurilor
nu stabilesc algoritmul de protecție; **nu este demonstrat un kernel principal
în clar** și nu a fost încercată decriptarea lui.

updatemode.self furnizează metadata ELF64 x86-64, entry `0x400080`, tip `0xfe00`,
trei PT_LOAD; payloadurile SELF sunt declarate criptate. Nu este un loader de
cold boot autonom demonstrat. SceSysCore.elf, SceShellCore.elf și libkernel.sprx
există, dar sunt tot containere SELF, indiferent de extensie.

eap/eap_kernel.ebin este un kernel auxiliar etichetat EAP, cu ELF32 ARM în
header, entry `0xc000202c`, trei PT_LOAD și payload declarat protejat. Nu este
kernelul amd64 principal și nu a fost folosit pentru alt experiment.

Sunt disponibile directoare de servicii/sistem, componente VSH, firmware
Titania în SLB2, containere etichetate secure-loader, metadata de disc Sony,
fonturi și resurse grafice. Nu avem un hypervisor separat în clar identificat,
un protocol hardware dedus complet sau ABI-ul original al loaderului.
Am citit și configurațiile clare spmem-prx.txt și vsh_prefetch_list.dat:
ele numesc biblioteci grafice/video și servicii ShellCore, fără să descrie
registrele CPU, parametrii kernelului sau un ABI de cold entry. Referințele
și hashurile lor sunt în dependency-evidence.json; nu sunt importuri rezolvate
sau dependențe demonstrate în execuție.
Formatele nesuportate sunt inventariate ca atare, fără a le declara automat
criptate sau executabile.

[Inventarul componentelor](PHASE15_1060_COMPONENTS.md) conține tabelul complet
al segmentelor principale, intervalele și hashurile. JSON-ul păstrează toate
cele 8.050 fișiere, extents și metadata programelor disponibile.

## 4. Ce schimbă față de fazele 13/14

10.60 îmbunătățește concret accesul la **componente statice ale distribuției**
față de PUP-ul 13.60 protejat. Nu remediază lipsurile de loader/CPU, per-CPU,
memorie și platformă ale capturii live 13.60. Aceasta rămâne un artefact de
alt firmware și alt tip; niciun byte, pointer, slide sau entry nu este transferat.

Nu există un checkpoint coerent sau o imagine autentică bootabilă demonstrată.
Milestone-ul Sony maxim rămâne cel istoric: **105 instrucțiuni 13.60**, apoi
`#GP(0)` la `ffffffff9ea9263d`, reprodus anterior pe custom și upstream.
În faza 15 s-au executat **zero instrucțiuni Sony 10.60**.

Am revăzut QEMU și configurațiile existente. Mecanismele standard x86-64 și
modelul limitat Titania TX nu furnizează serviciile/protocoalele SoC și
loaderul Sony lipsă. Nu a fost demonstrat un defect arhitectural și nu a fost
modificat QEMU. Nu am creat răspunsuri hardware false sau patchuri proprietare.

[Raportul de fezabilitate](PHASE15_1060_BOOT_FEASIBILITY.md) explică fiecare
condiție și compară update-ul 13.60, captura live și inputul 10.60.

## 5. Răspunsurile de acceptare

1. **Autentic și valid?** Structura accesibilă este coerentă și verificată;
   proveniența criptografică Sony a fișierului transformat nu este autentificată.
2. **Ce este decriptat?** Headerul extins PUP și suficiente fluxuri pentru
   extragere/decompresie și două filesystemuri clare. Nu toate payloadurile interne.
3. **Ce se extrage?** Toate intervalele PUP, componentele și fișierele accesibile
   prin formatele implementate, inclusiv 3.173 fișiere directe exFAT și membri ZIP.
4. **Kernel principal în clar?** Niciunul demonstrat; componenta ID 5 rămâne opacă.
5. **Loader și entry contract?** Metadata de programe există; contractul original
   de bootstrap și un loader în clar utilizabil nu au fost obținute.
6. **Prerechizite mai bune?** Da pentru inventar/analiză statică; insuficiente pentru boot.
7. **Poate QEMU executa un component de boot autorizat 10.60?** Nu există un input
   de boot verificat și un contract care să justifice execuția în această fază.
8. **Blocaj exact?** Kernel încărcabil în clar absent, ABI/registre/mapări/metadata
   originale necunoscute, dependențe de platformă și servicii încă neimplementate.
9. **Experiment justificat?** Nu; nu a fost efectuat și nu a fost creat un launcher.
10. **Următorul pas?** Pachet autorizat de kernel/loader efectiv utilizabile și
    contract original/verificabil pentru exact acest build, ori checkpoint coerent
    și interfață de resume. Oprim calea speculativă până la acele dovezi.

## 6. Unelte, limite și validare

```powershell
.\scripts\analyze-firmware-1060.ps1
python scripts/validate-firmware-1060.py
python scripts/document-firmware-1060.py
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v *> build/phase15-python.log
python scripts/record-phase15.py
```

PowerShell folosește exact calea confirmată și verifică mărimea/SHA-256 înainte
de a invoca Python-ul propriu. Nu caută numai în rădăcina firmware și nu
redescarcă nimic. Fișierele existente sunt acceptate numai după recalcularea
bytes-ilor așteptați din sursă și verificarea hashului; nu sunt suprascrise.
Scrierea nouă folosește `.partial` și publicare exclusivă, fără clobber.

Extractorul limitează dimensiuni, expansiune, număr/depth, validează căile și
respinge traversal, nume Windows rezervate, symlinkuri ZIP și metode criptate.
Un copil nesuportat este raportat fără a opri frații independenți. Nu există
exec, mount sau operație de decriptare în fluxul de extragere.

**134 teste Python/qtest trecute, fără skip**, incluzând 20 teste noi pe fixture-uri
independente: PUP/ELF32/64/SELF, extents de bloc, CRC/Adler/EOF, cache fără
suprascriere, căi malițioase, exFAT fragmentat, checksumuri, bitmap și lanțuri
ciclice. Inventarul complet este recalculat printr-o a doua extracție cu
verificarea fișierelor existente și comparat identic, inclusiv metadata și hashuri.

Originalul 10.60, PUP-ul 13.60, captura live, checkoutul de referință și cele trei
executabile QEMU sunt reverificate. Dovezile Phase 14 și arhiva de 418 fișiere
Phase 12 sunt păstrate/verificate. Suitele OS/SMP/CPL3/framebuffer/Vulkan nu au
fost rerulate fără schimbări runtime; rezultatul istoric Vulkan **171/27/22/22**
nu este prezentat ca rulare nouă.

Sursele de format fixate la commituri și limitele lor sunt în
sources.json (`evidence/phase15/sources.json`, excluded local research artifact): definițiile PUP/SELF, specificația
Microsoft exFAT, gABI ELF și zlib. Numele publice și comentariile uneltelor nu
înlocuiesc verificarea conținutului local. Au fost citite exclusiv; nu s-au
executat binare sau scripturi descărcate.

manifest.json (`evidence/phase15/manifest.json`, excluded local research artifact) leagă hashurile uneltelor,
rapoartelor și dovezilor. Datele brute rămân locale și ignorate de Git.
`main` rămâne `613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`.
