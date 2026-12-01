# Early pmap mapping laboratory — 18 noiembrie 2026

Baseline verificat la început: worktree `build/mpbs-runtime-lab/`,
branch `experimental/mpbs-runtime-lab`, HEAD `8ddb38b`, worktree curat.
Referințele `experimental/phase3-boot=2a76896` și `main=613b0e8` și cele
nouă fișiere istorice necomise din worktree-ul principal sunt păstrate.
Nu s-a reinstalat și nu s-a recompilat QEMU. NASM-ul existent construiește
loaderul, iar QEMU existent execută instrucțiunile originale.

## Rezultatul

REP-ul original de la `FFFFFFFF80494174` termină natural în candidații B și C:
RDI `14550000 → 16581000`, RCX `406200 → 0`, RIP `FFFFFFFF80494177`.
**72.356 de instrucțiuni originale sunt verificate integral într-o singură
rulare RSP**, cu ambele zeroizări pmap terminate și helperul
`FFFFFFFF807FA640` revenit la `FFFFFFFF80AA37F7`.

Profilul accelerat a continuat până la un `MOV CR3` original retras natural:
`FFFFFFFF80AA44AC: 0F22DA`, CR3 `200000 → 14575000`, RIP `FFFFFFFF80AA44AF`.
Următorul fetch nu este mapat în root-ul nativ: PML4[511] și PDPT[510]
sunt prezente, **PD[5] lipsește**. Walk-ul independent prezice #PF de
instruction fetch, eroare `0x10`; acest fetch nu a fost executat.
Nu s-a suprimat o excepție și nu s-a mutat RIP manual.

Același cod fizic `108944AC` apare în root-ul nativ la
`FFFFAFE1108944AC` și `FFFFFFFF908944AC`, în timp ce execuția curentă este
la `FFFFFFFF80AA44AC`. Nici stiva și GS curente nu trec auditul noului root.
Aceasta identifică o dependență rămasă de plasare/translație a kernelului;
nu demonstrează care era contractul original Sony. Nu au fost adăugate
aliasuri de kernel în root-ul Sony pentru a forța continuarea.

Pmap `FFFFFFFF80AA3480` **nu a revenit**. Main initialization, SYSINIT real
și userspace Sony nu sunt demonstrate. Nivelurile 1–5 ale experimentului
sunt susținute de execuție; nivelul 6 nu este atins.

## REP, ownership și diferențialul cerut

Captura originală din `rep-baseline-state.json`:

| Registru | Valoare înainte de REP |
| --- | --- |
| RIP / opcode | `FFFFFFFF80494174` / `F348AB` |
| RAX | `0` |
| RDI | `14550000` |
| RCX | `406200` = 4.219.392 QWORD-uri |
| RFLAGS / DF | `6` / `0` |
| RSP | `FFFFFFFF83630C60` |
| CR0 / CR3 / CR4 | `80010033` / `200000` / `620` |
| EFER | `D01` |
| CR2 după primul fault | `14550000` |

Intervalul este exact `[14550000,16581000)`, `2031000` octeți, `2031`
pagini. CLD a fost executat imediat înainte. Nicio iterație nu fusese
executată înaintea fault-ului capturat. CALL-ul original este
`80AA3704 → 80494140`; pmap aliniază fizic începutul la 64 KiB și
calculează numărul de pagini din acoperirea spațiului virtual, apoi
helperul bzero setează RCX=RSI/8. Datele indică pool-ul de tabele pmap.

| Candidat | Mapare inițială opt-in | Rezultat independent în acea rulare |
| --- | --- | --- |
| Referință | nemapat | 31.053; #PF la primul store |
| A | `14550000 → 14550000`, 4 KiB | 512 store-uri, apoi #PF la `14551000`; REP nu este retras |
| B | `[14550000,16581000)` identity | REP complet; 31.087; al doilea REP întâlnește o mapare absentă |
| C | același VA, PA `[18000000,1A031000)` | același control flow și 31.087; scrierile apar în backing-ul separat |

B și C demonstrează că primul REP are nevoie de backing valid; nu dovedesc
că identity mapping era contractul Sony. În plus, mai târziu CR3 și
legăturile între tabele folosesc adrese fizice native: backing-ul separat
nu poate fi considerat echivalent pentru întreaga inițializare pmap.
C a fost oprit la următoarea dependență, înainte de acea presupunere.

Toate paginile laboratorului sunt supervisor, RW, NX, din RAM-ul real de
512 MiB. Intervalele sunt verificate față de kernel, stack, preload,
quarantine, MPBS și arena de tabele. Nu se modifică harta EFI inițială:
prima regiune este alocarea revendicată de codul pmap, nu o rezervare nouă
care ar muta chiar alocatorul testat. C este backing separat, de laborator,
verificat ca liber pentru această încercare limitată.

## Continuarea țintită

Fiecare mapare suplimentară provine dintr-un nou stop executat și un calcul
nativ concret, nu din extinderea automată la fiecare fault:

| Profil | Noua alocare observată și mapată |
| --- | --- |
| D | VA `FFFFAFE116581000`, PA `16581000`, `61000` octeți; REP cere `60930` = `2031*48` octeți de metadate |
| F | VA `FFFFAFE116800000`, PA `16800000`, `2000000` octeți; nou REP nativ, primul store a faultat efectiv |
| G | VA `FFFFAFE118800000`, PA `18800000`, `10000` octeți; `1FFF` pointeri plus terminator nul, helperul `80BA61E0` |
| H | aceleași mapări; observă un singur MOV CR3 original și se oprește înainte de fetch-ul nemapat |

Arena loaderului se extinde numai explicit la `60000` octeți pentru F/G/H,
cu ownership separat pentru `[240000,260000)`, în RAM E820 liber.
Profilul original și arena sa nu se schimbă când opțiunea este oprită.
Nu se modifică ELF-ul, instrucțiunile, branch-urile sau frame-urile CPU.

## Verificare și eficiență

`run-mpbs-lab.py` este extins cu `--pmap-profile`; configurația lipsește
implicit. Folosește mapper-ul existent și walker-ul independent, ownership,
payload diagnostic `A7`, snapshot fizic înainte/după REP, frame-uri #PF,
RDI/RCX și RIP observate. Un REP parțial nu este numărat ca instrucțiune
retrasă. Bufferele dense pentru RAM-ul nou evită milioane de intrări Python
per octet. Verificatorul reconstruiește și compară toate scrierile observate.

Rularea `full-rsp/D-full-rsp-checkpoint` are **72.356 independente**,
fără prefix împrumutat și fără batch-uri. Fiecare eveniment scalar provine
din pachetele RSP; cele două REP-uri mari sunt verificate prin starea CPU,
walk pe fiecare pagină și întregul conținut fizic al intervalului scris.

Profilurile accelerate folosesc un prefix TCG comparat cu trace-ul vechi,
apoi QEMU `-icount shift=0,align=off,sleep=off` și breakpoints native.
Bucla de metadate produce exact **41.200 evenimente icount**, aceleași
41.200 instrucțiuni deja verificate prin RSP în `metadata-02`.
Batch-urile păstrează snapshot-uri ale întregului RW, inclusiv BSS, și ale
pool-urilor, toate diferențele și oprirea înaintea handlerelor #UD/#GP/#PF.
O limită inițială a verificatorului pentru IMUL a fost completată corect,
cu verificarea rezultatului semnat și a CF/OF definite.

**5.885.019 în H este un total mixt de evenimente, nu un total de
instrucțiuni originale retrase sau verificate independent.** Batch-urile
icount pot include iterații interne REP și încercări de fault; rămân
etichetate separat. Nu însumăm execuții diferite. Stările și milestone-urile
de execuție se bazează pe breakpoints, registre și RAM efectiv capturate.

## Reproducere

Din `build/mpbs-runtime-lab/`, cu output nou la fiecare rulare:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
py -3.13 scripts/run-mpbs-lab.py --execute --observe-final-page-fault `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/A-minimal-identity.json `
  --pmap-profile configs/pmap-lab/B-exact-identity.json `
  --pmap-profile configs/pmap-lab/C-exact-separate.json `
  --output evidence/pmap-runtime-lab/reproduction-01

py -3.13 scripts/run-mpbs-lab.py --execute --max-steps 85000 `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/D-full-rsp-checkpoint.json `
  --output evidence/pmap-runtime-lab/reproduction-full-01
```

H se rulează cu `--pmap-profile configs/pmap-lab/H-native-cr3-observation.json`
și `--fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20`.
`inspect-native-pmap.py <director-H>` repetă auditul root-ului fără execuție.
Runner-ul verifică automat capturile; `summarize-pmap-lab.py` le compară,
iar `package-mpbs-evidence.py --root evidence/pmap-runtime-lab` păstrează
capturile comprimate și indexează toate originalele din `runs`, fără ștergeri.

`evidence/pmap-runtime-lab/results.json` și `native-root-audit.json` din H
sunt rapoartele compacte. Capturile eșuate/intermediare sunt păstrate și
marcate separat. Regresii: **418/418**, incluzând cele 398 vechi; paging live:
**12/12 pe QEMU proiect și 12/12 pe upstream**, rerulate în această iterație.

Kernel SHA-256: `8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
QEMU SHA-256: `a4a71de08cae97be9cefb90465f3147dc84b9c6ff62824fe00f1fe9da97cbb4b`.
Rezultatele sunt experimente sintetice, fără afirmații de fidelitate Sony.
