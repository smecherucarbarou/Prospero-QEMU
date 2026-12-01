# Globe 7.00: contractul DBG_EXTN_CFG și primul #GP nativ măsurat

**Blocajul MSR este confirmat prin execuție, nu rezolvat.** O implementare care
acceptă valoarea `1` nu este justificată de documentația găsită. Kernelul rămâne
la **15.806 instrucțiuni originale retrase și verificate**; noul WRMSR este
încercat, produce #GP(0) și nu este numărat ca instrucțiune încheiată.

Continuare din `67b81922e1ae5f41896352d9fba9c2a18ef1261b`, la 16 noiembrie 2026,
pe `experimental/phase3-boot`. Fără modificări în QEMU, fără recompilare și fără
push. Handoff-ul rămâne experimental; nu este ABI-ul autentic Sony.

## 1. Ce putem stabili despre registru

Indexul `C000010F` este numit `MSR_AMD_DBG_EXTN_CFG` de Linux. Documentația AMD
APM 24593 rev. 3.39, figura 13-6, pagina tipărită 401/PDF 463, descrie mecanismul
arhitectural LBR Stack: activare prin **bitul 6**, restul câmpurilor rezervate,
inclusiv bitul 0. Suportul se identifică prin CPUID `80000022:EAX[1]`.
[Manual AMD, copie a documentului original](https://www.cs.wm.edu/~smherwig/readings/manuals/amd/sdm/amd64_arch_programmers_manual-vol2-system_programming.pdf#page=463).
PDF-ul a fost hash-verificat și figura a fost inspectată vizual. Nu presupunem
că această descriere definește extensiile custom Sony.

Linux `brs.c` v6.10 descrie separat BRS pentru familia 19h/Zen 3: bitul 2,
câmpuri specifice și biții 4:3 obligatorii. Bitul 0 este rezervat și acolo.
Valoarea Sony `1` nu activează nici mecanismul arhitectural de mai sus, nici
BRS-ul descris de Linux. Nu transferăm layout-ul unei familii către alta.

Profilul măsurat al configurației curente este `AuthenticAMD`, familia `17h`,
model `01h`, stepping `2` (EPYC), maxim basic `Dh`, maxim extins `8000001Eh`.
Răspunsul brut înregistrat pentru `80000022` conține EAX=`7`, dar intrarea este
**în afara maximului anunțat**; acei biți nu sunt un anunț valid de LBR Stack.
Noul analizor aplică această limită explicit. Nu am modificat CPUID.

PPR 54945 rev. 3.03 pentru familia 17h a fost verificat și nu a furnizat o
definiție pentru acest index. Textul OSRR public a fost căutat separat. Sursa
upstream QEMU inspectată nu are implementare explicită pentru el; comportamentul
generic ignore/zero nu constituie specificație hardware. URL-urile, versiunile,
hash-urile disponibile și erorile de acces sunt în `public-sources.json`.

**Semantica exactă a bitului 0 pe CPU-ul Sony rămâne necunoscută.** În modelul
curent, funcționalitatea nu este expusă/implementată, iar politica strictă
produce #GP. Nu există o bază pentru un registru R/W arbitrar sau pentru un
model care doar păstrează 0/1. Acceptarea valorii ar fi o ipoteză nouă de hardware.

## 2. Consumatori Sony și limita inferenței

Scanarea reproductibilă găsește două candidate `MOV ECX,C000010F` în segmentele
executabile originale. Nu exclude construirea indirectă a indexului:

| Adresă | Context |
| --- | --- |
| `ffffffff80a19e0a` | Inițializarea CPU: EAX=1, EDX=0, WRMSR la `80a19e0f` |
| `ffffffff80628d51` | Traseu static care citește `1DB/1DC`, scrie 1 în `C000010F`, apoi 1 în `1D9` |

Al doilea traseu este condiționat de tipul de trap 10. FreeBSD definește
[T_TRCTRAP=10](https://raw.githubusercontent.com/freebsd/freebsd-src/release/9.0.0/sys/amd64/include/trap.h),
iar registrele precedente sunt last-branch source/target. Este o inferență
consistentă cu rearmarea înregistrării pentru debugging; nu este un simbol Sony
autentificat și traseul **nu a fost executat** în experiment. Susține investigarea
unui efect hardware de debug, fără să demonstreze semantica bitului sau că o
implementare state-only este suficientă. Nici absența unor citiri ulterioare,
nici lipsa dependențelor funcționale nu sunt demonstrate.

## 3. Ce am implementat și măsurat

Am refolosit loaderul, QEMU și RSP/QMP existente. Modul nou de diagnostic al
loaderului rulează numai cod propriu, fără a încărca firmware Sony. Handlerul
propriu recuperează numai de la cele două opcodes RDMSR/WRMSR ale probei, pentru
a testa mai multe cazuri. Captura Sony nu recuperează și nu execută handlerul.
Build-ul implicit al loaderului rămâne identic, verificat de preflight-ul vechi.

Probe proprii, câte 12 operații, cu watchdog de 15 s și fără NIC/discuri:

| CPU/politică | Rezultat |
| --- | --- |
| EPYC strict | 11 #GP(0); controlul RDMSR EFER reușește |
| EPYC-Rome strict | Același rezultat |
| qemu64 strict | Același rezultat |
| EPYC legacy | Zero #GP; citirile necunoscute întorc zero; scrierile sunt ignorate |

Sunt verificate RDMSR și WRMSR pentru valorile 0, 1, 2, 3, 4, 18h, 40h și
FFFFFFFFFFFFFFFFh, o citire finală și un index vecin necunoscut. RIP-urile,
eroarea zero, mailbox-ul și excepțiile din trace sunt confruntate. Controlul
legacy demonstrează de ce dezactivarea politicii stricte ar crea un fals succes.
Probe suplimentare păstrează contractul existent FS/GS/KERNEL_GS și controlul
legacy: toate cele patru cazuri din `test-msr-canonical.py` trec.

Nu am adăugat stare per-vCPU, mască de suport, reset sau migrare pentru un
registru nedocumentat. Comportamentul CPU, feature exposure, binarul QEMU și
formatul de migrare sunt neschimbate; nu există impact nou asupra Linux.

## 4. Execuția Sony nouă

O singură încercare nouă, cu TCG, CPU explicit strict/coherent-TSC, 512 MiB,
timeout 45 s, fără NIC/discuri host. E820 este reverificat înainte de entry.
Run: `runs/20261116T164742.463457Z-globe700-scalar-handoff`.

Observerul admite exclusiv WRMSR-ul de la frontieră, cu inputul deja măsurat.
Pune breakpoint-uri hardware la handlerul #GP nativ și la fallthrough, pentru a
distinge faultul de o eventuală reușită neașteptată. Nu scrie registre sau memorie
prin debugger și nu substituie IDT-ul Sony.

Rezultatul real:

```text
WRMSR fault RIP = ffffffff80a19e0f, RCX=c000010f, RAX=1, RDX=0
Vector = 13 (#GP), error code = 0
IDT gate address = ffffffff8446c040
Native handler entry = ffffffff804b67a0, CS=20h, IST=0
RSP before = ffffffff83630fb8
RSP at handler = ffffffff83630f80
Frame: error=0, RIP=ffffffff80a19e0f, CS=20h, RFLAGS=10046h,
       saved RSP=ffffffff83630fb8, SS=28h
```

Sunt verificate alinierea stivei, RF salvat pentru fault, toate GPR-urile și
bazele FS/GS/CR/EFER păstrate. CR0=`80010033`, CR3=`200000`, CR4=`620`,
EFER=`d00`, GS_BASE=`ffffffff84480b80`, CR2=0. Transferul prin IDT este real;
prima instrucțiune a handlerului **nu a fost executată**. Nu s-a suprimat faultul.

**15.806 retrase, 15.814 evenimente de verificare, opt opriri REP parțiale
excluse; plus o instrucțiune faulting neîncheiată. Zero progres dincolo de
frontiera anterioară.** Fără timeout sau eroare de observer, un singur #GP, exit 0
după QMP quit. Snapshot-urile RX rămân identice; modificările RW sunt explicate
de scrierile native verificate și de cadrul hardware al excepției.

Rutinele preload, boot parameters, PCPU, DPCPU și identificare CPU sunt din nou
confirmate prin reveniri. Configurarea CPU la `ffffffff80a19c30` nu s-a încheiat.
Main init `ffffffff80bc9030` nu a revenit. Cel mai nou mecanism demonstrat este
livrarea #GP prin IDT-ul original; nu kernel boot complet, scheduler sau userspace.

## 5. Blocaj și reproducere

Blocajul exact rămâne contractul hardware cerut de scrierea Sony a bitului 0 în
`C000010F`. Este necesară documentație specifică sau o captură verificabilă de pe
hardware-ul corespunzător, care să stabilească access checks, bit masks și efectul
asupra înregistrării de branch/debug. O implementare QEMU fidelă trebuie apoi
testată pentru starea per-vCPU, reset și migrare. Nu este justificat să declarăm
că simpla păstrare a valorii ar rezolva această cerință.

Nu am continuat în handler după primul fault real și nu am făcut o nouă încercare
identică. Cele 14.970 relocări externe și regiunea disputată rămân neelucidate și
nemapate. ELF, kdata și extrasele sistemului sunt neschimbate. Primul proces Sony
necesită în continuare rezolvarea contractului CPU și finalizarea inițializării
native, memoriei și căii de boot/storage; nu a fost pornit niciun userspace.

**188 teste trecute, fără skip**, inclusiv cinci teste noi pentru limite CPUID,
mailbox-uri corupte, validarea gate-ului și cadrul exact #GP. Cele 48 operații
MSR proprii și patru cazuri ale suitei canonice sunt suplimentare. Dovezile vechi
sunt verificate față de blob-urile Git; manifestele includ hash-urile capturilor
brute locale. Logurile mari sunt gzip fără pierderi, iar snapshot-urile brute
rămân în `runs`.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts\analyze-globe-debugextn.py
python scripts\run-globe-msr-once.py          # preflight, fără execuție
python scripts\verify-globe-preload.py        # dovezi precedente, fără QEMU
python scripts\verify-globe-msr.py            # captura nouă, fără QEMU
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts\record-globe-msr.py            # păstrare/manifest, fără execuție
```

Receipt-urile `own-msr-attempts-claimed.json` și `sony-fault/attempt-claimed.json`
sunt consumate și nu se șterg pentru relansare. Fără patch Sony, implementare
fictivă de MSR, bypass sau push.
