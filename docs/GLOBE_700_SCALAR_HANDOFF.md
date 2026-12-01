# Globe 7.00 — contract scalar, helper proces/thread și preload recuperat

**215 instrucțiuni Sony originale retrase și verificate. Helperul original de
inițializare a legăturilor proces–thread s-a încheiat. Rutina principală
`ffffffff80bc9030` nu s-a încheiat; niciun proces userspace Sony nu a pornit.**

Continuare la 16 noiembrie 2026, în `<repo>`, pe `experimental/phase3-boot`,
din `9adccbf35f1a1daa119f0ed9b88880f3d91165f9`. `main` rămâne
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Fără push.

## 1. Contractul celor trei adrese joase

Am urmărit 77 referințe directe și RIP-relative în textul original, inclusiv
funcția de conversie `ffffffff80bc9db0` și getterele `ffffffff80bccc50/70`.
Disasamblările GNU independente sunt în `evidence/globe700-handoff`.

| Adresă | Tip observat | Comportament original verificat |
| --- | --- | --- |
| `9bf4c` | uint64 LE nealiniat | Copiat la `8446d238`; selectorul devine `uint32(510 + (valoare >> 30))` |
| `9bf54` | uint64 LE nealiniat | Copiat la `8446d240`; getterul însumează cele două componente de plasare, iar getterul invers scade suma |
| `9b6f4` | uint64 LE nealiniat | Copiat la `8446d248`; este delta scăzută din adresele fizice înainte de adăugarea bazei virtuale kernel |

Fiecare qword este apoi șters explicit de kernel. În consumatorii urmăriți,
valorile sunt **scalari de adresare**, nu pointeri către structuri de boot.
Nu am identificat producătorul original Sony. Scanarea textului găsește numai
citirile și ștergerile absolute pentru aceste trei adrese; nu exclude orice
scriere indirectă posibilă. Originea de loader/bootstrap este o inferență,
susținută de utilizarea lor imediat după entry.

Am recitit și hash-verificat cele **653 ELF-uri însoțitoare**. Cele 12 apariții
literale ale adreselor nu produc decodări candidate de acces absolut în
ferestrele inspectate. Metadata text selectată nu documentează câmpurile.
Nu a fost identificat astfel un loader autentic; SELF/NAND protejate nu au
fost interpretate sau decriptate.

Pentru fereastra noastră, baza rezultată este `ffffffff80000000`. Consumatorul
original implementează:

```text
kernel_va = window_base + physical_address - physical_delta
physical_address = kernel_va - window_base + physical_delta
```

`physical_delta = 0x0fdf0000` este calculată din maparea existentă:
`PA 10000000 ↔ VA ffffffff80210000`. Am verificat conversia dus–întors pentru
începutul și ultimul byte al fiecărui segment. Câmpurile de plasare 0/0 sunt
alegerea explicită a coordonatelor laboratorului fără slide virtual, **nu
presupunerea că loaderul Sony a furnizat zero**. Valorile originale nu sunt
declarate recuperate din această alegere.

## 2. Relocări: test structural și coroborare nouă

Am construit două imagini de memorie derivate, numai în `build/globe-derived`,
fără a schimba headerele originale și fără a le executa. În fiecare au fost
aplicate și recitite toate **67.212 relocări**, verificate și prin înregistrările
pyelftools. Un al treilea test verifică aritmetica la bias ipotetic `200000`.

- Extensia minimă până la `ffffffff84701870` acoperă toate scrierile, însă
  lasă **5.093 pointeri în afara imaginii candidate**: 5.092 după capăt și
  unul înaintea primului PT_LOAD.
- Extensia până la `ffffffff84754000` acoperă adresele pointerilor din sufix,
  dar nu recuperează dimensiunile și conținutul obiectelor. Pointerul rămas
  înaintea primului LOAD este `ffffffff80200000`, în regiunea bazei imaginii,
  nu o dovadă automată de corupere.
- În cei 162.936 bytes ai primei extensii, RELA furnizează 119.760 bytes de
  câmpuri pointer; **43.176 bytes rămân fără conținut recuperat**.

Nu există o corecție istorică validată a politicii originale de încărcare.
Imaginile derivate nu au fost încărcate în QEMU și nu au devenit un kernel
„reparat”. Dovezi: `derived-relocations.json`.

### Preload original observat în kdata

Am identificat și validat o singură listă coerentă la **`kdata+386a000`**, de
**1.488 bytes**, cu nouă înregistrări și terminator. Parserul verifică
header-ele uint32 tip/lungime, limitele și paddingul la 8 bytes. Gramatica
coincide cu [FreeBSD subr_module.c](https://github.com/freebsd/freebsd-src/blob/0d9d75b124880ee5a3aeb5c2af92a04340c02bef/sys/kern/subr_module.c)
și cu parcurgerea nativă Globe. Nu este o înregistrare creată de noi.

| Tag | Conținut observat |
| --- | --- |
| `1` / `2` | `kernel` / `elf kernel` |
| `3` | Adresa runtime `ffffffff93e70000` |
| `4` | Dimensiunea `44c9bf8` |
| `9004` | Hartă EFI, payload `500` bytes, 26 descriptori de câte 48 bytes |
| `8008` | Capătul fizic `1833c000` |
| `8006` | Adresa fizică a environment-ului `1833a000` |
| `8002` | Header ELF64 de 64 bytes |
| `8005` | PT_DYNAMIC runtime `ffffffff95598000` |

Dimensiunea `44c9bf8` este **exact întinderea PT_LOAD declarată în ELF**.
Adresa imaginii, entry-ul din headerul inclus și PT_DYNAMIC produc independent
același bias `13c60000`. După normalizarea exclusiv a entry-ului pentru
comparație, headerul inclus este identic cu toți cei 64 bytes ai headerului
ELF furnizat. Aceasta este o coroborare nouă a identității/layout-ului; nu
autentifică procesul de captură sau un context CPU de cold boot.

Prin urmare, extinderea BSS peste tabela RELA externă nu este susținută de
footprint-ul declarat în metadata runtime. Rolul exact al sufixului și politica
loaderului original rămân nerezolvate; nu îl declarăm eliminabil.

Formatul EFI este verificat și de consumatorul original `ffffffff80bcde40`:
citește dimensiunea/stride-ul și începe descriptorii la payload+`20`.
Tagul și câmpurile au corespondent public în
[FreeBSD x86 metadata](https://github.com/freebsd/freebsd-src/blob/release/11.0.0/sys/x86/include/metadata.h)
și [efi_md](https://github.com/freebsd/freebsd-src/blob/release/11.0.0/sys/sys/efi.h).
Harta capturată descrie aproximativ **33,94 GiB de memorie convențională**,
plus regiuni rezervate/MMIO, și nu corespunde mașinii de laborator de 512 MiB.
**Lista recuperată nu a fost replayată în QEMU.**

## 3. Modificarea handoff-ului și izolarea

Același QEMU custom, același loader binar ca în proba de 28 de instrucțiuni,
aceleași PT_LOAD și aceleași PFN-uri experimentale ale stivei. Singura
modificare guest: o pagină identitate RW/NX la `9b000`, cu cele trei qword-uri
explicite `0`, `0`, `0fdf0000`. Accesul este limitat de observer la aceste
câmpuri; ceilalți bytes ai paginii nu sunt acceptați ca metadata cunoscută.

Fără kdata, extensii RELA sau obiecte proces/thread injectate. Nu s-au modificat
instrucțiuni Sony, verificări CFI, hypercalls, MSR-uri necunoscute ori protecții.
TCG single-thread, un vCPU, 512 MiB, watchdog **20 s**, trace maxim 8 MiB,
fără NIC/discuri/host filesystem guest; QMP și RSP numai loopback.

## 4. Două rulări și corecția verificatorului

Prima: `runs/20261116T075018.798665Z-globe700-scalar-handoff`.
Au fost verificate 133 instrucțiuni complete înainte ca observerul să respingă
prima iterație REP la `ffffffff80494174`: RCX `8→7`, RDI `+8`, RF `0→1`.
Nu este un fault al kernelului. Închiderea prin harness are exit 1, fără a fi
reclasificată drept shutdown OS. Toate dovezile originale sunt păstrate în
rădăcina `evidence/globe700-handoff` și în directorul rulării.

Eroarea era în modelul de flaguri al observerului. Sursa QEMU existentă
`target/i386/tcg/translate.c:1325–1425` setează RF între iterațiile single-step
și îl curăță la ieșirea REP. Regula arhitecturală este documentată în
[Intel SDM, debug exceptions / RF](https://www.intel.co.uk/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-3b-part-2-manual.pdf).
Am corectat modelul, **fără a masca RF**, și am validat întâi captura eșuată
offline. Nu a fost necesară o corecție QEMU sau schimbare de guest.

Rularea separată cu observer corectat:
`runs/20261116T075358.426682Z-globe700-scalar-handoff`.
Receipt propriu și dovezi în **`evidence/globe700-handoff/rf-corrected`**.
Nu a fost repetată pentru validare; verificările ulterioare sunt offline.

## 5. Rezultatul execuției originale

**215 instrucțiuni retrase**, 187 după frontiera anterioară de 28. Sunt
202 adrese originale distincte, dintre care **174 adrese noi**. Numerele
dinamice includ reapelarea unor rutine originale; nu sunt confundate cu numărul
adreselor unice. Cele 223 comenzi single-step includ opt evenimente REP
parțiale, excluse din numărul instrucțiunilor retrase.

Fiecare pas are bytes comparați cu ELF-ul original, registre înainte/după,
citiri, stores și flaguri definite, corelate cu pachetele RSP brute.
Nu există scrieri GDB de registre/memorie sau software breakpoints.
Toate cele patru segmente file-backed au hashuri identice înainte/după;
toate cele **17.614 mapări și permisiuni** sunt verificate din tabelele citite.

Helperul `ffffffff80d3b9f0`, inclusiv tail-call-ul său, a revenit real la
`ffffffff80bc90f3`. Codul original a construit relațiile din BSS:

```text
thread[8]          = ffffffff83e44de0   (obiect proces)
process[10]        = ffffffff83e44750   (primul thread)
process[18]        = ffffffff83e44760   (legătura de coadă)
process[b38]       = 1
thread[e4]         = 4
```

Acestea sunt obiecte inițializate de kernel, nu un proces executat ori un
scheduler funcțional demonstrat. Numele proc0/thread0 sunt interpretări
structurale; nu pretindem simboluri Sony oficiale.

## 6. Frontiera și cauza ei

Funcția cea mai avansată atinsă este **`ffffffff80dec710`**, compatibilă cu
parcurgerea/relocarea preload. Oprirea deliberată este la
**`ffffffff80dec74b: mov eax,[rbx]`**, cu **RBX=`ffffffff846da000`**.
Aceasta este adresa virtuală calculată corect din modulep-ul laboratorului.
Pagina nu este mapată și nu conține încă un contract preload furnizat.
Nu a fost executată instrucțiunea și nu s-a produs un #PF.

Registre finale: RSP `ffffffff83630f90`, RBP `ffffffff83630fa0`,
CR0 `80010033`, CR3 `200000`, CR4 `20`, EFER `d00`, CR2 zero și bazele
FS/GS/KERNEL_GS zero. Nicio excepție CPU observată; timeout neatins; exit 0
după QMP quit. Rutina principală de inițializare nu a revenit.

Următorul handoff necesită metadata conform gramaticii acum recuperate,
adrese convertite pentru maparea efectivă, o hartă EFI coerentă cu RAM-ul și
rezervările guestului și spațiu rezervat pentru stack-ul solicitat de kernel.
Lista runtime recuperată nu poate fi copiată literal: include adrese mutate și
topologia fizică a altei mașini. Trebuie păstrată și separarea față de obiectele
RELA externe încă neexplicate. Această fază oprește noua execuție la prima
dependență nefurnizată; nu introduce date de succes pentru a o depăși.

## 7. Teste, reproducere și păstrare

**167 teste Python/qtest trecute, fără skip**: cele 152 păstrate și 15 noi.
Acoperă conversiile de adresă, accesul NX, aliasurile registrelor, carry/
overflow/branch, CALL/RET, REP/RF și captura primei erori, limitele relocărilor,
gramatica preload și EFI, inclusiv extente suprapuse sau overflow.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts\analyze-globe-handoff.py
python scripts\test-globe-derived-relocations.py
python scripts\recover-globe-preload.py
python scripts\run-globe-handoff-once.py       # numai preflight
python scripts\verify-globe-handoff.py        # numai dovezi deja salvate
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts\record-globe-handoff.py        # recalculare offline + manifest
```

Cele două comenzi de execuție deja consumate au fost `--execute`, respectiv
`--execute --rf-corrected`; receipt-urile lor împiedică repetarea automată.
Nu se șterg pentru relansare. Binarele derivate și memoria brută rămân locale,
în `build`/`runs`; commitul conține cod, teste și dovezi limitate. ELF-ul,
kdata, QEMU, dovezile anterioare și istoricul sunt păstrate. Nu s-au relansat
Alpine, demonstrații grafice ori alte sisteme în locul kernelului Sony.
