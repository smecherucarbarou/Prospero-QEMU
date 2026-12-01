# Phase 11 — încercare reală pe captura kernel Sony 13.60

**Instrucțiuni din captura Sony furnizată au executat pe QEMU-ul nostru.**
Entry-ul și nouă instrucțiuni sunt verificate pas cu pas, cu octeți identici
inputului și efect real în memorie. Kernelul continuă apoi până la un
**#GP(0) la `ffffffff9ea9263d`**, urmat de double/triple fault. Nu apare bannerul
Sony, nu se ajunge la configurarea device-urilor sau SceSwapper. Nu este boot
PS5 OS complet și nu este o demonstrație sintetică prezentată drept kernel.

Raport finalizat la 15 noiembrie 2026; experimentele arhivate sunt din
13 noiembrie 2026. Bază Git
`006709e4a19cd65e63b37a2a76967e44abf497d3`, ramură păstrată
`experimental/phase3-boot`. `main` rămâne la
`613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8`. Commitul nou este în răspunsul
final și prin `git log -1 --format=%H -- docs/PHASE11_REPORT.md`. Nu se face push.

## 1. Proveniență și autorizare

Utilizatorul a confirmat explicit în această fază: **„Ele provin din ps5 ul
meu, research ul meu, am dreptul”**, ca răspuns la întrebarea despre imaginile
locale. Declarația este acceptată și legată de hashurile inputurilor executate
în `evidence/phase11/authorization.json`. Nu s-a cerut din nou aceeași autorizare.
Aceasta este declarația proprietarului, nu o certificare juridică independentă.
Atribuirea Sony 13.60 se bazează pe captura furnizată și metadata existente;
nu s-a efectuat autentificare de semnătură Sony a capturii raw.

Nu au fost descărcate binare proprietare, decriptate PUP-uri, extrase chei sau
reconstruite componente protejate lipsă. Fișierul decomprimat exista deja și
a fost folosit direct. Nu a fost refăcut un kernel din fragmente sau patchuri.
Kernelul, dumpul, PUP-ul și fișierele referinței sunt păstrate neschimbate.

## 2. Inventarul exact

| Artefact local | Bytes | SHA-256 |
| --- | ---: | --- |
| `firmware/PS5UPDATE.PUP` | 1.247.471.104 | `767a94eac034d33907a6ff57af05bc30ce057258ad1cf4b5ffb75d5e21112561` |
| `third_party/ps5-kernel-qemu/wp3_boot/trampoline.elf` | 23.516 | `4969dd7709136d60bb12db15c9ca586d511b8245735fe3800c2dcf19c98600da` |
| `third_party/ps5-kernel-qemu/wp3_boot/kernel_raw.bin` | 65.224.704 | `ef8d1e12c8c32b1ce92e595ef056ba4743cf5904419fb23817e96268f88cccf4` |
| `research/kernel-1360/kernel-13.60-live.bin.gz` | 23.286.602 | `77c6010ef52269f3b451783ae9853d34ee82e15473dec2015884b79386f5370f` |
| `research/kernel-1360/kernel-13.60-live.bin` — executat | 103.546.880 | `c3f745e25dc25ee7afef89eb418b295b6334bbefe8aa17e6886483c35d78cddd` |
| `third_party/ps5-kernel-qemu/serial.log` | 59.794 | `a724e4488ca3107cba2c9b6375c80ab2f14de04b150a37b51c17a1bc53054ac8` |

Perechea ELF/raw de 65 MB este candidatul prezent în configurația locală de
referință. Hashurile sale actuale sunt verificate. Nu există un manifest de
launch istoric care să lege acel log de exact acei octeți și de un executabil
QEMU identificat. Nu se pretinde că am recuperat identitatea completă a
experimentului anterior din simpla prezență a fișierelor.

Captura de 103 MB este distinctă de imaginea reconstruită de 65 MB. Metadata
declară 688 pagini de date lipsă reprezentate prin zerouri și precizează că este
o captură live, nu un executabil cold-boot complet. Acest defect de completitudine
nu a fost „reparat” prin inventarea de conținut.

## 3. PUP inspectat numai read-only

PUP-ul are container exterior SLB2 v3, un entry `PS5UPDATE1.PUP` la offset 1024
și un header interior protejat. Identitatea prin SHA-256 plus dimensiune se
potrivește metadata Sony arhivate local:

- versiune `13.60.00.00`, tip Update;
- label `26.05-13.60.00.07-00.00.00.0.1`;
- SDK `13.60.00.07-00.00.00.0.1`;
- header interior: numai prefixul plaintext de 16 bytes este interpretat;
  restul nu este decriptat și nu este interpretat ca tabel de segmente.

Hashurile înainte și după inspecție sunt egale. Versiunea internă nu a fost
decriptată; semnătura nu a fost autentificată. PUP-ul nu este tratat ca kernel
executabil și niciun octet din acesta nu a fost executat. Rezultatul integral
este în `evidence/phase11/phase11-firmware.json`.

## 4. De ce nu s-a relansat loaderul de referință

Loaderul existent aplică activ patchuri în memoria kernelului. În sursa
`patches.inc`, linia 264, există `cfi_check_fail->ret (CFI disabled)`.
Recordul exact este prezent și în ELF-ul selectat, la offset de fișier **5286**.
Acesta schimbă o funcție de eșec CFI în RET/NOP. Nu este doar o descriere din
README sau o deducție din numele fișierului.

Constrângerea utilizatorului interzice bypass-ul protecțiilor. Prin urmare,
încercarea cu **perechea de referință efectivă** este respinsă înainte de
crearea unui proces QEMU, inclusiv după autorizarea proprietarului. Motivul
este această constrângere tehnică explicită, **nu lipsa dreptului declarat**.
Operația nu este mutată într-un script executabil manual și nu există flag
pentru a ocoli verificarea. `run.sh` și patcher-ele referinței nu sunt executate.

În plus, executabilul QEMU istoric nu este identificat. Așadar baseline-ul
istoric până la SceSwapper **nu a fost reprodus identic**.

## 5. Încercarea reală permisă

S-a construit un loader propriu, `guest/sony/loader.asm`, derivat din loaderul
Multiboot deja testat. Nu conține instrucțiuni Sony, patch table, fake pcpu,
thread/proc fabricate sau răspunsuri de succes pentru servicii lipsă. Hashul
loaderului rezultat este:
`c9b1b1aa8d7575f0fa99e0e81889b8263ee46d4073bf72a96b45185cd7c2e887`.

Acesta copiază captura existentă la PA `1e3f0000`, construiește mapările KVA și
DMAP și sare la `ffffffff9e642a90`. Stiva experimentală conține dword-urile
modulep/physfree; metadata și parametrii necunoscuți rămân zero. **Handoff-ul
este incomplet și nu este prezentat ca loader Sony reconstruit.** GS rămâne zero;
nu s-a inventat o structură per-CPU pentru a forța continuarea.

Configurația principală: `pc-i440fx-11.0`, TCG single-thread, 8 EPYC, 2 GiB,
TSC coerent/MSR strict activate, NIC absent, display absent, COM1/debugcon
capturate separat, Titania TX existent atașat. Paginile de bootstrap sunt
capturate efectiv din RAM și validate, inclusiv CR3 `80000`, KVA și DMAP 4 GiB.

QEMU custom folosit:
`build/qemu-display/qemu-system-x86_64.exe`, SHA-256
`1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc`.
Sursele rămân v11.0.0 la `98b060da3a4f92b2a994ead5b16a87e783baf77c`, cu
overlay-urile Phase 9. Backendul QEMU nu a fost modificat.

Inputurile sunt copiate într-un director privat și hash-uite din nou.
Înaintea primei instrucțiuni kernel, toată memoria relocată este salvată și
hash-uită: **cei 103.546.880 bytes corespund integral capturii originale**.
Nu s-a aplicat nicio modificare asupra imaginii pentru a obține entry sau loguri.

## 6. Execuția și milestone-urile

Observatorul GDB folosește numai breakpoints hardware, citiri și single-step.
Nu injectează instrucțiuni și nu scrie RIP/MSR/registre ori cod guest. Octeții
fiecărei instrucțiuni observate sunt comparați cu inputul hash-bound.

| Etapă cerută | Rezultat independent |
| --- | --- |
| QEMU pornește | Da; greeting QMP, versiune, hash, argv și 8 CPU capturate |
| Loaderul execută | Da; breakpoint la `100020`, magic Multiboot și pasul CLI confirmate |
| Long mode | Da; CS64, CR0.PG, EFER.LMA și CR3 confirmate |
| Kernel entry | Da; RIP `ffffffff9e642a90`, stivă și octeți din captură |
| Instrucțiuni Sony | Da, din captura furnizată; nouă pași direcți verificați, apoi execuție kernel până la fault |
| Banner Sony | Nu |
| Inițializare | Numai codul timpuriu de entry/init; niciun milestone de inițializare completă nu este validat |
| Device configuration | Nu |
| SceSwapper | Nu |

Primul efect observat este modificarea word-ului BDA `472` din `0000` în
`3412`, produsă de instrucțiunea originală. După nouă pași RIP ajunge la
`ffffffff9edf8790`. Captura, registrele înainte/după și transcriptul RSP sunt
în `entry-observation.json` și `gdb-transcript.json`.

## 7. Eșecul exact și cauza susținută de date

Primul fault este **#GP vector 13, error 0, CPL0**:

```text
RIP = ffffffff9ea9263d
GS_BASE = 0000000000000000
RAX = f000ff53f000ff53
CR2 = 0000000000000000
```

Secvența capturată și disasamblată read-only:

```text
ffffffff9ea92634  mov rax,[gs:0]
ffffffff9ea9263d  inc dword [rax+0x47c]
```

Citirea fizică de la adresa zero conține exact `f000ff53f000ff53`, aceeași valoare
ajunsă în RAX. Cu GS_BASE=0, kernelul citește zona vectorilor BIOS în locul
stării bootstrap așteptate. Adresa efectivă pentru INC este
`f000ff53f00103cf`, necanonică. #GP(0) este compatibil cu această stare și nu
este un page fault; CR2 vechi zero nu indică adresa accesului.

Urmează eșecul livrării excepției cu IDT-ul bootstrap neinițializat pentru acest
context, double fault și triple fault. `-no-reboot -no-shutdown` păstrează VM-ul
în starea `shutdown` pentru registre; hostul emite apoi QMP `quit`.
Exit QEMU 0 este rezultatul închiderii controlate, **nu shutdown OS reușit**.
Watchdog-ul nu a expirat; rularea principală finală durează aproximativ 5,35 s
incluzând pregătirea/capturile, cu limită de execuție QEMU de 10 s.

Concluzia susținută este **stare GS/handoff bootstrap incompletă**, nu un defect
QEMU demonstrat sau un eșec de decriptare. Nu s-au suprimat excepții și nu s-a
adăugat o structură falsă pentru a depăși frontiera. Frontiera MSR 0x1dd din
arhiva veche nu este atinsă în acest experiment.

## 8. Comparația reală cu upstream și cu referința istorică

Cu aceeași captură și exact același loader fără patchuri s-a rulat și QEMU
upstream curat, SHA-256
`a11aa3aaaee67001d99af049301ad2e39a032bb53fa93e6c005b74c688a562b5`, cu EPYC
simplu, 8 CPU și 2 GiB. Este un control **reference-style**, nu executabilul
istoric regăsit și nici relansarea loaderului de referință.

Upstream și custom ating aceleași instrucțiuni originale și produc același
prim #GP. Repetarea custom confirmă aceeași amprentă normalizată:
`d6f0d5f00ddadf97ddfc0295ebea9f6b2ea8dc100a5b233786f22d8daf203665`.

| Diferență | Istoric / control / custom |
| --- | --- |
| Imagine | Istoric: candidat reconstruit de 65 MB; nou: captura originală de 103 MB, identică în control și custom |
| Loader | Istoric: patchuri active inclusiv CFI; nou: loader original fără patchuri, handoff incomplet |
| CPU/MSR/TSC | Istoric: executabil neidentificat; control upstream EPYC simplu; custom strict/coherent. Niciun MSR neimplementat nu este atins înainte de noul fault |
| RAM | 2 GiB și 8 CPU în configurațiile comparate; nu se demonstrează startup AP Sony |
| Mapări | Referința publică descrie DMAP 1 GiB; noul loader are DMAP 4 GiB, capturat efectiv |
| GS/handoff | Referința creează fake pcpu; noul experiment nu inventează context și se oprește la primul consumator GS |
| UART | Referința patchuiește putc spre debugcon; custom păstrează Titania fizic. Noul kernel nu ajunge la UART/banner |
| IRQ/exception | Noi păstrăm faulturile și VM-ul la triple fault; nu schimbăm alocatorul IRQ sau kernelul pentru a avansa |

Logul istoric cu `SIE CONFIDENTIAL`, Build ID, device configuration și SceSwapper
rămâne distinct. Nu avem o reproducere nouă a acelor milestone-uri.

## 9. Launcher PowerShell

Fișier: `scripts\run-sony-experiment.ps1`.

```powershell
# Încercarea reală autorizată, fără patchuri; rezultatul așteptat este eșecul GS.
.\scripts\run-sony-experiment.ps1 -Mode Custom `
  -AuthorizationRecord evidence\phase11\authorization.json

# Numai verificările, fără QEMU.
.\scripts\run-sony-experiment.ps1 -Mode Custom `
  -AuthorizationRecord evidence\phase11\authorization.json -InspectOnly

# Perechea legacy este respinsă înainte de execuție: conține patchul CFI.
.\scripts\run-sony-experiment.ps1 -Mode Reference `
  -AuthorizationRecord evidence\phase11\authorization.json `
  -KernelPath third_party\ps5-kernel-qemu\wp3_boot\kernel_raw.bin

# Control upstream permis: aceeași captură și loaderul propriu fără patchuri.
.\scripts\run-sony-experiment.ps1 -Mode Reference `
  -AuthorizationRecord evidence\phase11\authorization.json `
  -LoaderPath build\phase11\loader\loader.bin
```

Suportă și `-QemuPath`, `-KernelPath`, `-LoaderPath`, `-TimeoutSeconds` 1–30.
Inputurile trebuie să treacă validarea de hash, autorizare și loader nonpatching;
o declarație arbitrară nu aprobă un kernel/loader necunoscut sau patcherul CFI.
Procesul QEMU deținut de harness este oprit la watchdog, cu stdout/stderr,
COM1/debugcon, excepții și exit status păstrate. Scriptul tipărește `REPORT=...`.
Codul 0 al launcherului înseamnă observație originală verificată, nu boot OS;
2 înseamnă preflight blocat, 1 înseamnă că dovada execuției nu a fost obținută.

## 10. Regresii și commit

Baseline: 84 teste Python/qtest. Final: **88, fără skip**, inclusiv verificarea
blocării CFI înainte de QEMU și teste contra falsificării dovezilor de entry.
Au trecut 6 scenarii SMP, 2 de privilegii, 12 scenarii sintetice plus repeat,
4 MSR, 3 Alpine cu scheduling/userspace/persistență VirtIO/shutdown și
3 framebuffer. Vulkan rămâne **171/27/22/22**. Controllerul a rămas pasiv.
Aceste regresii nu înlocuiesc experimentul Sony descris mai sus.

Recorderul recalculează execuția și cauza faultului din capturi, verifică
toată relocarea, egalitatea octeților custom/upstream/repeat și păstrarea
originalelor. Dovezile sunt în `evidence/phase11/manifest.json`. Imaginile
Sony complete și dumpurile complete de RAM nu sunt comise; rămân local în
directoarele izolate ale rulărilor. QEMU și stable main sunt nemodificate.

## 11. Blocajul rămas și următorul pas

Autorizarea proprietarului este înregistrată. Blocajul curent este **contractul
real de bootstrap/per-CPU GS și starea coerentă necesară unei capturi live**,
plus dependențele de platformă încă nedemonstrate. Nu poate fi dedus un pcpu
valid doar din faptul că un pointer este canonic sau din succesul probei SMP.

Următorul experiment relevant: documentarea din surse/date autorizate a
valorii și structurii GS de bootstrap și a contractului handoff, apoi o nouă
încercare cu același kernel nemodificat și cu verificarea acelei stări la
entry. Nu se dezactivează CFI și nu se înlocuiesc serviciile originale cu succes
necondiționat pentru a reproduce artificial logul istoric.
