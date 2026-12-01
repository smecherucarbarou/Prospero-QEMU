# MPBS runtime laboratory — 18 noiembrie 2026

Worktree: `build/mpbs-runtime-lab/`, branch
`experimental/mpbs-runtime-lab`, pornit de la `2a76896`.
`experimental/phase3-boot`, `main`, kernelul original, kdata, firmware-ul,
executabilele QEMU istorice și dovezile anterioare sunt păstrate. Fără push.

## Rezultate măsurate

| Profil | Inițializare | Instrucțiuni originale verificate în acea rulare | Oprire |
| --- | --- | ---: | --- |
| A | octetul `i`: `(0xA5 + 37*i) & 255` | 18.176 | selector sintetic invalid, `FFFFFFFF808C4DBE` |
| B | zero | 18.173 | același selector invalid |
| C | zero, numai octetul de la offsetul paginii `0x360 = 0x20` | 31.053 | #PF nativ la `FFFFFFFF80494174` |

Toate trei execută natural `488B00` la `FFFFFFFF808C483F` și ajung la
`FFFFFFFF808C4842`. A citește `FCD7B28D68431EF9`; B și C citesc zero.
REA/Ghidra a fost folosit doar pentru consumatorul imediat `808C47F0`.
Octetul `0x360` este urmărit prin copia nativă către `FFFFFFFF841BEE30`,
apoi mascarea cu `0x60` și comparațiile cu `0x20`/`0x40` la `808C4D60`.
Semnificația Sony a selectorului rămâne necunoscută.

Apeluri originale completate după frontieră, verificate prin CALL, stivă și RET:

- `FFFFFFFF808C47F0` → revenire `FFFFFFFF80BC9FE3`;
- `FFFFFFFF80C875F0` → `FFFFFFFF80BC9FE8`;
- `FFFFFFFF80BCE130` → `FFFFFFFF80BCA009`;
- `FFFFFFFF80BC8EA0` → `FFFFFFFF80AA3684`.

C intră efectiv în pmap: CALL `FFFFFFFF80BCA010` → `FFFFFFFF80AA3480`.
Pmap nu revine. Bzero-ul apelat ulterior cere `0x2031000` octeți la VA
`0x14550000`. Primul `REP STOSQ` produce #PF, eroare `2`, CR2=`14550000`.
RIP de fault: `FFFFFFFF80494174`; oprire la handlerul Sony
`FFFFFFFF804B6410`, înainte de prima sa instrucțiune. Niciun octet al
acestei zeroizări nu este scris. Frame-ul CPU de 48 de octeți și trace-ul
QEMU confirmă excepția. Nu s-a adăugat o mapare pentru acest nou blocaj.

Nivelurile experimentale 1–5 sunt demonstrate, inclusiv intrarea în pmap.
Main initialization nu revine; SYSINIT real și userspace Sony nu sunt demonstrate.

## Date, mapări și numărătoare

Se adaugă exact pagina VA `FFFF80000009B000..FFFF80000009BFFF`, cu PA
`1F000000..1F000FFF`: RAM real din guest-ul de 512 MiB, rezervare proprie,
supervisor, read-only, NX. Nu este o afirmație despre baza, adresa fizică
sau conținutul MPBS original. Sunt construite trei pagini intermediare de
tabele; cele 17.624 de mapări existente rămân identice și devin 17.625.
RAM-ul injectat este capturat fizic înainte și după execuție.
Rezervarea EFI este actualizată numai în profilul de laborator.

31.053 este numărătoarea unei singure execuții, verificată integral offline
din pachetele RSP, perechi de registre, citiri/scrieri, opcoduri ELF, flags
definite, snapshot-uri RX/RW și page walk independent. REP parțiale nu se
numără ca instrucțiuni retrase. Instrucțiunea de fault nu se numără.
Sunt 13.631 instrucțiuni de la frontiera MPBS inclusiv. Prefixul are acum
17.422, cu 142 mai mult decât vechiul profil, deoarece rezervarea EFI
suplimentară schimbă execuția consumatorului hărții. Nu însumăm rulări.

Modul rapid folosește `exec,nochain`, `one-insn-per-tb` și breakpoint la
frontieră, apoi verificarea RSP precisă. Trace-ul TCG poate repeta intrări
TB înainte de retragere: contorul rapid este **inferat și comparat cu
trace-ul scurt verificat**, nu prezentat ca verificare completă per
instrucțiune. În `fast-final`: 17.422 prefix inferat + 13.631 suffix
verificat, în aceeași rulare; 31.053 total inferat. Registrele la frontieră
și toate scrierile native ale prefixului sunt comparate cu RAM-ul live.
Observator: aproximativ 34,5 s complet versus 16,9 s pentru prima rulare
rapidă reușită; timpii diferă între rulări.

Nu s-a modificat QEMU. Au fost extinse doar predicțiile observatorului
pentru instrucțiunile x86 întâlnite: ROL 16-bit, XCHG între registre,
MOVBE, RORX, ANDN și ADC/SBB. Instrucțiunile sunt executate de QEMU.
Problema single-step + read-watchpoint a fost corectată folosind continue
cu read-watchpoint și breakpoint de succesor; capturile eșuate se păstrează.

## Reproducere

Din worktree, folosind un director output nou la fiecare execuție:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
py -3.13 scripts/run-mpbs-lab.py --execute --observe-final-page-fault `
  --profile configs/mpbs-lab/A-diagnostic.json `
  --profile configs/mpbs-lab/B-zero.json `
  --profile configs/mpbs-lab/C-selector20.json `
  --output evidence/mpbs-runtime-lab/reproduction-01
```

Fără `--execute`, runner-ul pregătește/auditează și nu pornește QEMU.
Loaderul normal nu importă profilul; parametrul opțional `laboratory` este
`None` implicit. Configurațiile și executabilul MSR existent sunt verificate
prin SHA-256. Profilurile măsurate sunt reutilizate, fără reinstalări.
Într-un worktree nou trebuie reutilizate local kernelul original, directorul
cu QEMU existent, `third_party` și Python/Capstone. Junction-urile actuale
sunt numai pentru aceste intrări și `runs`; build-urile loaderului sunt izolate.

Runner-ul execută verificatorul independent automat, produce comparația
JSON și păstrează manifestul, datele injectate complete, tabelele observate,
RSP/QMP comprimate, comanda QEMU, hashurile și snapshot-ul surselor.
`scripts/package-mpbs-evidence.py` inventariază capturile și comprimă
copiile mari fără să șteargă originalele din `runs`.

## Dovezi și controale

- `evidence/mpbs-runtime-lab/results.json`: rezultat compact;
- `confirmed/*/independent-verification.json`: dovada integrală A/B/C;
- `confirmed/*/report.json.gz`, `gdb-transcript.json.gz`: capturi complete;
- `fast-final`: verificarea separată a instrumentării rapide;
- `matrix-03/C-flag-bit`: două valori explicite (`+6D6=02`, `+6D8=08`)
  schimbă ramura consumatorului și flag-ul nativ `841BEE68` la 1;
- `matrix-05/C-selector40`: valoarea alternativă 0x40, stop ulterior distinct;
- `strict-runtime`: controalele MSR private cu profilul sintetic oprit;
- `paging-project` și `paging-upstream`: 12/12 cazuri paging pe fiecare QEMU;
- `regressions-398.log`: 398/398, incluzând cele 373 existente și 25 noi.

Kernel SHA-256: `8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
QEMU SHA-256: `a4a71de08cae97be9cefb90465f3147dc84b9c6ff62824fe00f1fe9da97cbb4b`.
Aceste rezultate nu validează contractul hardware Sony sau MPBS autentic.
