# Globe 7.00: preload pentru guest, PCPU/DPCPU și inițializare CPU

**15.806 instrucțiuni Sony originale retrase și verificate în QEMU-ul existent.
Codul nativ a încheiat preload, parametrii de boot, PCPU, DPCPU și identificarea
CPU; a instalat GDT, IDT și GS. Inițializarea principală rămâne incompletă.**

Continuare la 16 noiembrie 2026 din `e1b321edd6c38a1ef2e85887e6f440ab8a142806`,
pe `experimental/phase3-boot`. QEMU nu a fost recompilat. Acesta este un handoff
experimental compatibil cu consumatorii observați, nu contractul autentic Sony.

## 1. Ce reprezintă adresa preload

`ffffffff846da000` era rezultatul conversiei **argumentului modulep ales de
laborator**, nu un pointer descoperit în firmware și nici dovada că ultimul
PT_LOAD trebuie mărit. Argumentul de la RBP+4 este un PFN de 4 KiB. Codul original
îl deplasează, îl convertește fizic–virtual și îl parcurge la `80dec710`, prin
antete uint32 tag/lungime și payload aliniat la 8 octeți. În captura precedentă
pagina nu avea backing.

Gramatica este confirmată separat de lista recuperată din kdata și de FreeBSD
`subr_module.c`/`linker.h` (sursele fixate și hash-urile există în
`evidence/globe700-handoff/public-sources.json`). Lista recuperată descrie
dimensiunea originală `44c9bf8` și o altă topologie RAM; nu a fost reluată în guest.

Am alocat o listă nouă de **960 octeți**, cu aceleași nouă tipuri de record și
terminator, pentru configurația reală a experimentului:

| Obiect | Fizic | Virtual kernel | Dimensiune |
| --- | --- | --- | --- |
| Environment gol, sintetic | `14544000` | `ffffffff84754000` | 4 KiB |
| Lista preload de laborator | `14545000` | `ffffffff84755000` | 4 KiB |
| Stivă cerută de codul original | `14546000` | `ffffffff84756000` | 16 KiB |
| Alocare DPCPU | `1454a000` | `ffffffff8475a000` | 16 KiB |

PFN modulep=`14545`, PFN prim fizic liber=`14546`. Codul nativ își avansează
singur limita liberă la `1454e000`. Dimensiunea stivei provine din scalarul
original la `820c8598` și deplasarea cu 14; șablonul DPCPU are `d50` octeți,
`81949ac0..8194a810`, rotunjit de kernel la 16 KiB.

MODINFO_ADDR pornește ca adresa fizică `10000000`; **codul original** o rescrie
la `ffffffff80210000`, verificat în memoria QEMU la modulep+`30`.
MODINFOMD_ENVP și KERNEND sunt fizice; DYNAMIC este adresa de link `81938000`.
Antetul ELF de 64 octeți este copiat fidel. Nu am prezentat aceste valori de
laborator drept valori Sony. Cele trei scalare joase din experimentul anterior
și conversia `kernel_base + PA - 0fdf0000` sunt păstrate explicit.

## 2. EFI coerent cu QEMU

Un guest propriu a oprit QEMU înaintea primei instrucțiuni a loaderului nostru;
nu a încărcat cod Sony. Am citit E820 din Multiboot, `query-memory-size-summary`
și primul FlatView din `info mtree -f`. RAM măsurat: `20000000` (512 MiB), fără
memorie adăugată. E820 este verificat din nou în execuția Sony înainte de entry.

Constructorul EFI folosește intervale, nu iterație prin paginile rezervării PCI
de 12 GiB. RAM liber este rotunjit spre interior; rezervările spre exterior și
au prioritate. Nu există ConventionalMemory în afara RAM sau în golurile E820.
Sunt rezervate primul MiB, loaderul, capacitatea tabelelor, imaginea originală,
zona RELA neclară și alocările de mai sus. Ultimii 128 KiB `1ffe0000..20000000`
rămân rezervați pentru firmware. IOAPIC, HPET și APIC-MSI apar ca MMIO tip 11,
nu ca RAM. Rezervările înalte BIOS/PCI sunt păstrate ca rezervate.

Rezultat: **15 descriptori** sortați, fără suprapunere; antet 32 octeți,
stride 48, versiune 1, conform structurii recuperate/FreeBSD. Memoria EFI
convențională totală este `1b951000` octeți. Descriptorii sunt generați pentru
laborator, nu sunt metadata Sony recuperată. Nu afirmăm că allocatorul VM a
consumat deja întreaga hartă: experimentul se oprește înaintea acelei dovezi.

## 3. Relocări și separarea memoriei

Toate cele 67.212 RELA rămân în audit. Cele 14.970 destinații externe și
dimensiunile obiectelor lor nu sunt rezolvate de această etapă. PT_LOAD nu este
extins, nu sunt încărcați octeți kdata presupus echivalenți și nu se fabrică
obiecte lipsă. Nu s-au aplicat relocări generale în guest.

Noua alocare începe după plafonul tuturor adreselor cunoscute ale destinațiilor
și addend-urilor RELA. `ffffffff846da000..ffffffff84754000` rămâne **nemapat**.
Această limită acoperă adrese cunoscute, nu dovedește dimensiunile obiectelor.
Există și un pointer sub prima încărcare, care rămâne neexplicat.

O citire a unui câmp file-backed cu RELA nerezolvată oprește observerul, dacă
cei opt octeți nu au fost produși între timp de codul nativ verificat. Prin
urmare nu acceptăm în tăcere pointeri nerebazați. Noile pagini sunt RW/NX,
nu se suprapun cu cele existente și nu creează aliasuri fizice.

## 4. Loader, observer și execuție efectivă

Loaderul existent primește opțional descriptorii inițiali CS=`20`, DS=`28` și
selectorul compatibil pentru handlerul său fail-stop. Sunt aliasuri GDT ale
laboratorului necesare tranziției la GDT-ul instalat de kernel. Configurația
implicită veche rămâne identică, verificată de hash-ul din pregătirea veche.
Codul Sony nu este modificat.

Observerul verifică operații întregi, descriptorul accesat implicit la încărcări
de segmente, LGDT/LIDT prin HMP, FS/GS/EFER și CR-uri prin ABI-ul RSP și răspunsuri
CPUID măsurate printr-un guest propriu. 1.184 combinații leaf/subleaf sunt
capturate; profilul comun de 1.152 este identic cu măsurarea precedentă.
Frunzele ignorând subleaf sunt justificate prin implementarea QEMU; OSXSAVE
respectă CR4. Nu ascundem TCG și nu adăugăm capabilități CPU.

REP-urile mari se încheie la un breakpoint hardware pe instrucțiunea următoare;
registrele și toate scrierile sunt verificate. Un REP complet se numără o dată.
Opt opriri REP intermediare sunt excluse. Nu sunt trimise comenzi RSP de scriere
memorie/registre sau breakpoint-uri software.

Au existat **două încercări Sony noi**, fiecare cu limită automată 45 s:

| Captură | Rezultat verificat | Observație |
| --- | --- | --- |
| `runs/20261116T090230.445749Z-globe700-scalar-handoff` | 10.275 retrase; 10.283 evenimente | Watchdog în identificarea CPU; ultimul răspuns GDB lipsește. Nu este fault kernel. |
| `runs/20261116T090425.415111Z-globe700-scalar-handoff` | **15.806 retrase; 15.814 evenimente; 1.657 RIP distincte** | Oprire înaintea dependenței MSR; fără timeout, erori de observer sau excepții observate; exit 0. |

Între încercări am corectat costul observerului: `recv(1)` pentru fiecare octet
a fost înlocuit cu un buffer de recepție, păstrând framing, checksum și ACK.
Nu s-a schimbat handoff-ul ori comportamentul CPU. Prima captură este păstrată
integral; numărătorile încercărilor nu sunt adunate. Diferența 15.591 față de
215 reprezintă instrucțiuni dinamice, nu 15.591 adrese noi.

Rutine finalizate prin RET observat:

| Rol observat/inferat din cod | Intrare | Revenire observată |
| --- | --- | --- |
| Relocarea pointerului preload | `80dec710` | `80bc72d0` |
| Helper bootstrap/preload | apel indirect către `804b2440` | `80bc910f` |
| Parametri boot/environment | `808f6ee0` | `80bc9118` |
| PCPU | `806e4830` | `80bc9399` |
| DPCPU | `806e48b0` | `80bc93c5` |
| Identificare CPU | `80b2f3d0` | `80bc9b33` |

Toate adresele scurte din acest tabel au prefix `ffffffff`. Sunt roluri rezultate
din analiză, nu simboluri Sony autentificate. Helperul proces/thread deja
demonstrat este păstrat. PCPU/DPCPU sunt inițializate de cod original;
acest lucru nu demonstrează scheduler, VM, storage sau proces userspace.

## 5. Blocaj exact

Ultimul apel: `ffffffff80bc9b33 -> ffffffff80a19c30`, configurare CPU nativă.
Oprire **înainte** de `ffffffff80a19e0f: wrmsr`, opcode original `0f30`:

```text
RCX=c000010f RAX=1 RDX=0
RSP=ffffffff83630fb8 RBP=ffffffff83630fc0
GS_BASE=ffffffff84480b80 FS_BASE=0 KERNEL_GS_BASE=0
CS=20 SS=DS=ES=FS=GS=28
CR0=80010033 CR3=200000 CR4=620 CR2=0 EFER=d00
```

Linux identifică indexul drept `MSR_AMD_DBG_EXTN_CFG` în
[msr-index.h v6.10](https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/include/asm/msr-index.h).
Aceasta nu validează semantica bitului 0 pentru CPU-ul Sony; nu transferăm
semantica altor familii AMD. QEMU-ul actual nu are implementare pentru acest
index. Sursa locală `target/i386/tcg/system/misc_helper.c` tratează scrierile
necunoscute prin `unhandled_write`, iar CPU-ul folosit are strict MSR activ.
Sursa prezice #GP dacă am continua; **nu a fost executat WRMSR și nu pretindem
un #GP observat**. Nu am introdus ignore-MSR, succes fictiv sau patch Sony.

Rutina principală `ffffffff80bc9030` nu a revenit. Următorul progres cere un
contract documentat și testat pentru acest MSR/CPU și implementarea fidelă în
emulator, apoi rezolvarea dependențelor native întâlnite, inclusiv RELA/range-uri
încă neelucidate, VM, întreruperi și boot storage. Primul proces Sony poate fi
investigat ca execuție numai după aceste inițializări. Nu am lansat userspace,
servicii, VSH sau un înlocuitor de sistem.

## 6. Teste, dovezi și reproducere

**183 teste trecute fără skip**, cu QEMU-ul custom configurat pentru qtest.
16 teste noi verifică EFI/E820, limite, suprapuneri, aliasuri, RELA nerezolvate,
ISA și protocolul RSP fragmentat/coalescent. Validarea offline verifică din nou
perechile brute RSP, citirile/scrierile, opcode-urile originale, flags definite,
HMP GDT/IDT, 17.624 mapări și snapshot-urile originale. RX rămâne identic;
schimbările RW sunt explicate exclusiv de scrierile native verificate.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts\prepare-globe-preload.py       # numai build/preflight offline
python scripts\verify-globe-handoff.py       # captura precedentă, fără QEMU
python scripts\verify-globe-preload.py       # ambele capturi noi, fără QEMU
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts\record-globe-preload.py       # manifest/păstrare, fără execuție
```

Comenzile efectiv consumate au fost `run-globe-preload-once.py --execute` și
`--execute --output evidence\globe700-preload\buffered-rsp`. Receipt-urile se
păstrează; nu se șterg pentru a repeta. Guestul folosește TCG, un CPU, 512 MiB,
fără NIC, discuri host sau rețea externă. GDB/QMP sunt locale procesului propriu.

`evidence/globe700-preload/validation.json` conține rezultatul recalculat;
`preload-plan.json`, profilele RAM/CPUID, launch/QMP/RSP și logurile sunt păstrate.
JSON-urile voluminoase sunt gzip fără pierderi, cu SHA-256 comprimat/decomprimat;
copiile brute și snapshot-urile segmentelor rămân în `runs`. Manifestul păstrează
hash-uri pentru toate snapshot-urile locale folosite la validare. Nicio imagine
firmware originală nu este inclusă în noul commit. ELF, kdata, QEMU, dovezile
anterioare, `main` și istoricul sunt verificate și păstrate; fără push.
