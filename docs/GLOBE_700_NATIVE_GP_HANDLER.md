# Globe 7.00: execuția handlerului #GP original

**Cazul C: dependență CPU suplimentară înaintea dispatch-ului.** Am verificat
**8 instrucțiuni originale ale handlerului**, separat de baseline-ul de
**15.806 instrucțiuni de inițializare**. Prima citire de diagnostic,
`RDMSR 1DD` la `ffffffff80451fe1`, produce un #GP(0) imbricat. Nu am demonstrat
recuperare, panică sau debugger; niciun IRETQ nu a fost executat.

Continuare din `0f0515bba613811c6d455689496ae54e80cb2b80`, pe
`experimental/phase3-boot`, 16 noiembrie 2026. ELF, kdata, QEMU, `main` și
dovezile anterioare sunt păstrate. Fără patch Sony, modificare CPU sau push.

## 1. Reluarea și corectitudinea cadrului hardware

Procesul capturii precedente fusese închis. Am refăcut bootul neschimbat și
faultul real WRMSR, în loc să injectez registre, memorie sau un checkpoint.
Primul rezultat de excepție trebuie să coincidă integral cu captura precedentă,
inclusiv registrele, descriptorul IDT, memoria veche și cadrul nou.

Poarta vectorului 13 este la `ffffffff8446c040`, tip interrupt gate `8e`,
selector `20h`, IST=0, țintă `ffffffff804b67a0`. Contextul este CPL=0; se
folosește stiva curentă, fără schimbare de privilegiu sau selectarea unei stive
TSS. RSP este aliniat în jos la 16 octeți, apoi CPU depune 48 octeți:

| Câmp | Primul #GP | #GP din handler |
| --- | --- | --- |
| RIP care produce fault | `ffffffff80a19e0f` | `ffffffff80451fe1` |
| Operație | WRMSR `c000010f`, valoare 1 | RDMSR `1dd` |
| Cod eroare | 0 | 0 |
| RSP înainte | `ffffffff83630fb8` | `ffffffff83630ea0` |
| RSP după livrare | `ffffffff83630f80` | `ffffffff83630e70` |
| RFLAGS salvate | `10046h` | `10086h` |
| CS/SS salvate | `20h` / `28h` | `20h` / `28h` |

RF este salvat pentru fault, IF era și rămâne zero. Toate GPR-urile și
FS/GS/CR/EFER sunt confruntate înainte/după fiecare livrare. GS_BASE rămâne
`ffffffff84480b80`, FS_BASE și KERNEL_GS_BASE zero, CR0=`80010033`, CR3=`200000`,
CR4=`620`, EFER=`d00`, CR2=0. Ambele cadre sunt conforme pentru această poartă,
privilegiu și stare, atât în RSP/memorie, cât și în trace-ul QEMU.

## 2. Cele opt instrucțiuni executate

```text
ffffffff804b67a0  jmp ffffffff80451fb0
ffffffff80451fb0  sub rsp, e0h
ffffffff80451fb7  mov dword [rsp+78h], 9
ffffffff80451fbf  mov qword [rsp+80h], 0
ffffffff80451fcb  mov [rsp+30h], rax
ffffffff80451fd0  mov [rsp+18h], rcx
ffffffff80451fd5  mov [rsp+10h], rdx
ffffffff80451fda  mov rcx, 1ddh
```

Fiecare opcode provine din ELF-ul original și este verificat în memoria guest.
Registrele, flags definite și toate scrierile sunt verificate după single-step,
apoi reverificate independent din perechile brute RSP. Handlerul alocă `e0h`
octeți sub cadrul hardware, scrie tipul software **9** și adresa de fault zero,
apoi salvează RAX, RCX și RDX înaintea citirilor MSR. Tipul 9 este compatibil cu
T_PROTFLT din FreeBSD; nu este numărul vectorului hardware 13.

Frame-ul complet prevăzut de cod are `110h` octeți. Layout-ul static:

| Offset | Conținut |
| --- | --- |
| `00..70h` | Sloturi GPR; în acest prefix numai RDX@10h, RCX@18h și RAX@30h sunt salvate |
| `78h`, `7ch`, `7eh` | trapno, FS, GS |
| `80h`, `88h`, `8ch`, `8eh` | adresă, flags software, ES, DS |
| `90..d8h` | Zece qword-uri de diagnostic MSR |
| `e0h`, `e8h`, `f0h`, `f8h`, `100h`, `108h` | eroare, RIP, CS, RFLAGS, RSP, SS furnizate de CPU |

Ordinea de bază este comparabilă cu [frame.h FreeBSD](https://raw.githubusercontent.com/freebsd/freebsd-src/release/9.0.0/sys/amd64/include/frame.h),
cu zece qword-uri suplimentare Sony înaintea porțiunii hardware. Cadrul software
este **incomplet** la oprire; nu interpretăm sloturile încă nescrise ca registre
salvate. Cadrul hardware inițial de 48 octeți rămâne identic până la final.

## 3. Dependența întâlnită și ce nu s-a executat

La `ffffffff80451fe1`, RDMSR cu RCX=`1dd` este efectiv încercat și produce
al doilea #GP(0). Poarta originală conduce din nou la `ffffffff804b67a0`.
Breakpoint-ul hardware oprește **înainte de prima instrucțiune a reintrării**.
Nu este #DF: primul #GP fusese deja livrat, iar al doilea fault apare într-o
instrucțiune software din handler. Nu am continuat recursiv același eșec.

`1dd` este registrul legacy LastIntFromIP/LastExcpFromIp, documentat în
[PPR AMD 54945, pagina 89](https://kolegite.com/EE_library/datasheets_and_manuals/CPU/AMD_EPYC/Programming_manual_17h.pdf#page=89).
Este stare volatilă de diagnostic, cu reset zero și acces read-only. Resetul
zero nu descrie orice stare ulterioară de înregistrare a excepțiilor. QEMU-ul
nostru nu implementează acest registru; politica strictă respinge citirea.
Aceasta este o limitare CPU separată de WRMSR-ul Sony inițial, nu dovada unui
bug în handler.

Două guest-uri proprii, fără bytes Sony, au testat câte 12 citiri: `1dd`, `1de`,
`c0000110..c0000117`, `1d9` și controlul EFER. În strict: 11 #GP(0), EFER
funcțional. În legacy: citirile necunoscute întorc zero. Ultimul comportament
nu este dovadă de înregistrare hardware corectă și nu a fost folosit în Sony.

Static, după `1dd` urmează `1de` și opt registre `c0000110..17`. Apoi codul
restaurează cele trei GPR-uri, testează CS și un RIP special de IRET, face
SWAPGS condiționat, consumă GS:[20h], salvează segmentele și testează IF înainte
de STI. În contextul capturat, CPL salvat este zero, RIP nu este cel special
și IF este zero. **Aceste ramuri nu au fost executate**, deoarece citirea
primului MSR eșuează mai devreme.

Dispatch-ul static ajunge prin codul comun la `80629c40`, care poate consulta
un hook verificat și poate continua la `80628ba0`. Dacă dispatcherul revine,
există o coadă de restaurare la `804551f0` și IRETQ la `8045540d`. Acestea sunt
adrese cu prefix `ffffffff`, nu simboluri Sony autentificate. Structura este
comparată cu [exception.S FreeBSD](https://raw.githubusercontent.com/freebsd/freebsd-src/release/9.0.0/sys/amd64/amd64/exception.S).
Existența unei cozi IRET nu dovedește recuperarea acestui fault. Nu au fost
observate dispatcherul C, panică, debugger, modificarea RIP-ului salvat sau IRET.

## 4. Call site-ul WRMSR și cerința rămasă

Analiza CFG a rutinei `ffffffff80a19c30` arată că toate căile normale către RET
trec prin WRMSR-ul `ffffffff80a19e0f`. Tratarea apelurilor ca revenind și
excluderea faulturilor hardware sunt limite explicite ale acestei analize.
RAX=1, EDX=0 și ECX=`c000010f` provin din trei instrucțiuni constante consecutive
observate. Rutina conține și două CPUID pe alt traseu; niciunul nu este executat
pe traseul EPYC capturat, iar scrierea finală este comună ramurilor.

CPUID/vendor/familie controlează alte configurări din rutină, dar nu există în
acest CFG un bypass normal al scrierii finale prin lipsa feature-ului LBR Stack.
Aceasta nu identifică modelul Sony autentic și nu demonstrează semantica bitului
0. Al doilea consumator al aceluiași MSR, din traseul de trace-trap, rămâne
documentat în etapa precedentă.

**Verdict:** recuperarea sau caracterul fatal al faultului inițial nu pot fi
stabilite din execuția disponibilă, pentru că însuși prologul de diagnostic
întâlnește hardware neemulat înaintea deciziei. Cerința imediată este suportul
verificat pentru registrele legacy de diagnostic, inclusiv regulile de
înregistrare/control, starea per-vCPU, reset și acces. Banca Sony suplimentară
necesită separat documentație ori o captură hardware verificabilă. Nu am
introdus valori de diagnostic presupuse, acceptare fictivă de MSR sau patch-uri.

WRMSR-ul original **nu a fost reîncercat sau sărit de cod Sony**. Nicio rutină
nouă de inițializare nu s-a încheiat; main init `ffffffff80bc9030` nu a revenit.
Cele 14.970 relocări externe rămân neelucidate și regiunea disputată nemapată.
Niciun userspace Sony nu a pornit.

## 5. Dovezi și reproducere

O singură încercare Sony nouă: `runs/20261116T171314.300677Z-globe700-scalar-handoff`.
TCG, un CPU EPYC explicit strict, 512 MiB, watchdog 45 s, buget handler 128,
fără NIC sau discuri host. Rezultat: baseline **15.806**, handler **8**, două
instrucțiuni faulting neîncheiate (WRMSR și RDMSR), două #GP, fără timeout sau
eroare de observer, exit 0. Numărătorile sunt păstrate separat.

**192 teste trecute, fără skip**, incluzând patru teste noi. Validarea offline
verifică ambele cadre, toate perechile RSP, scrierile native și hardware,
snapshot-urile RX/RW, 17.624 mapări și lipsa comenzilor de scriere prin debugger.
Capturile vechi sunt comparate cu blob-urile Git. Logurile mari sunt gzip fără
pierderi; memoria brută rămâne în `runs`, cu hash-uri în manifestul de păstrare.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts\analyze-globe-handler.py
python scripts\run-globe-handler-once.py        # preflight, nu execută QEMU
python scripts\verify-globe-handler.py          # numai dovezile capturate
$env:PS5LAB_QEMU='build/qemu-display\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts\record-globe-handler.py          # păstrare și manifest offline
```

Receipt-urile sunt consumate și păstrate. Nu se șterg pentru relansări identice.
