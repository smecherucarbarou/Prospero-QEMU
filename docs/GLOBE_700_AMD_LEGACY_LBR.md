# Globe 7.00: legacy LBR și recursia handlerului #GP

16 noiembrie 2026. Continuare din `4955a86`, pe `experimental/phase3-boot`.

Kernelul original a executat acum 15.806 instrucțiuni de inițializare,
18 în primul handler și 18 în handlerul imbricat: **15.842 instrucțiuni retrase**
în aceeași încercare. Sunt 28 de execuții suplimentare față de vechea dovadă
15.806 + 8, reprezentând 10 adrese de instrucțiuni nou atinse. Citirile `1DD`
și `1DE` reușesc. Urmează recursie #GP la `C0000110`, înainte de dispatch,
panică, debugger sau IRETQ. Inițializarea principală nu a revenit.

## Contractul AMD documentat

CPU măsurat: `AuthenticAMD`, Family 17h, model 01h, stepping 2; configurația
QEMU `EPYC`. OSRR AMD 56255 rev. 3.03 acoperă modelele 00h–2Fh; căutările
în documentul public nu au găsit definițiile `01D9`, `01DD` sau `C000_0110`.
Această lipsă din index nu demonstrează absența registrelor din hardware.
Definițiile exacte pentru modelul selectat provin din PPR AMD 54945 rev. 3.03,
pagina PDF 89; regulile de actualizare provin din APM 24593 rev. 3.39,
§13.1.6.1, pagina tipărită 410 / PDF 472.

| MSR | Semnificație / acces |
| --- | --- |
| `1D9` | DebugCtl; bit 0 activează LBR; bit 1 BTF; biții 2–5 PB sunt stocare fără efect hardware în PPR selectat |
| `1DB`, `1DC` | Sursa și destinația ultimului transfer; read-only, reset 0 |
| `1DD`, `1DE` | Sursa și destinația branch-ului anterior excepției/întreruperii; read-only, reset 0 |

Cu LBR activ, evenimentul copiază vechea pereche LastBranch în LastInt și
înregistrează transferul către handler în LastBranch. #DB și ICEBP îngheață
toate cele patru înregistrări și dezactivează LBR; #MC păstrează LastInt.
În DebugCtl, bitul 6 este read-only/error-on-write-1; 63:7 sunt rezervate.
Registrele sunt per thread hardware, deci per vCPU în emulator.

Legacy LBR este documentat pentru CPU selectat. Este distinct de LBR Stack
modern din §13.1.8, care are altă detectare CPUID și alt control. Frunza
`80000022` este în afara maximului `8000001E` măsurat aici; răspunsul brut
pentru ea nu poate fi interpretat drept capabilitate LBR Stack.

Surse: [AMD OSRR 56255](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf),
[AMD APM 24593, copia documentului producătorului](https://www.cs.wm.edu/~smherwig/readings/manuals/amd/sdm/amd64_arch_programmers_manual-vol2-system_programming.pdf),
[AMD PPR 54945, copia documentului producătorului](https://kolegite.com/EE_library/datasheets_and_manuals/CPU/AMD_EPYC/Programming_manual_17h.pdf).
Hash-urile copiilor locale și paginile folosite sunt în
`evidence/globe700-lbr/public-sources.json`.

## Implementare experimentală separată

Patchul `qemu-overlay/patches/0005-tcg-amd-legacy-lbr.patch` se aplică peste
seria existentă 0001–0004, la QEMU `98b060da3a4f92b2a994ead5b16a87e783baf77c`.
Am inspectat implementarea upstream/pinned: există stare separată pentru Intel
architectural LBR/KVM; nu exista banca AMD legacy sau urmărirea ei în TCG.

Proprietatea **opt-in** `x-ps5lab-amd-lbr=on` necesită TCG, AMD Family 17h și
strict MSR. Valoarea implicită este off. Nu modifică CPUID. Toate cele 1.184
înregistrări CPUID au fost recapturate și sunt identice cu profilul precedent.

Modificări QEMU:

- `cpu.h` / `cpu.c`: cinci valori per vCPU, resetate prin resetul existent, și proprietatea opt-in.
- `tcg/system/misc_helper.c`: citiri, interdicția tuturor scrierilor în `1DB–1DE`, controlul DebugCtl, actualizări de branch și excepție.
- `tcg/translate.c`, `tcg/emit.c.inc`, `helper.h`, `tcg/helper-tcg.h`: hook-uri pentru transferurile near/far, condiționale luate, CALL/RET, IRET și instrucțiuni de apel sistem.
- `tcg/seg_helper.c`: actualizare după livrarea efectivă a excepției/întreruperii; o livrare care eșuează nu publică o destinație falsă.
- `machine.c`: subsecțiune de migrare cu toate cele cinci valori; configurațiile incompatibile sunt refuzate în ambele direcții.

**Aceasta este o aproximare limitată de laborator, nu emulare AMD completă.**
Acceptă LBR și stocarea inertă PB (`mask 3D`). BTF este valid în hardware,
dar nesuportat aici și produce explicit #GP; nu este reclasificat ca rezervat.
Traseele SMM/RSM, virtualizarea SVM/VMRUN, schimbările de task și detaliile
microarhitecturale nu sunt implementate/validate complet. Hook-urile far și
syscall sunt prezente, dar nu au aceeași acoperire runtime ca transferurile
near. INIT nu este prezentat ca verificat complet pentru LBR. Nu se expune o
capabilitate CPUID pentru a masca aceste limite.

Datele returnate nu sunt constante globale: proba proprie obține perechi
nenule egale cu adresele reale ale branch-urilor și excepțiilor. În încercarea
Sony, DebugCtl rămâne zero de la reset, iar bootstrap-ul verificat nu îl
activează. Numai în acel context înregistrările rămân legitim zero.

Executabil testat și folosit pentru Sony:
`build/globe-lbr/qemu-system-x86_64.exe`, SHA-256
`74e81e81dab8edcdf034dc2e69445b34eff825e7ab9b85c4642664a00a88a9f0`.
Executabilul istoric din `build/qemu-display` are în continuare SHA-256
`1c5cf91700650ec47878294068a49db867622237edc87c75401bbb42ea23d8fc`.
Scriptul nou de build incremental păstrează și restaurează executabilul
istoric. Rebuildul separat a produs alt hash de executabil; acesta nu este
subiectul probelor runtime raportate. Identitățile sunt separate în
`build-provenance.json`; nu pretindem reproducibilitate binară bit cu bit.

Aplicatorul overlay reconstruiește seria completă din sursa pinned într-un
director temporar, verifică exact stările cunoscute și refuză alte modificări.
Aceasta rezolvă verificările inverse ale patchurilor vechi, al căror context
este schimbat legitim de patchul 0005. Are test pentru aplicare repetată și
refuz atomic al unei modificări străine.

## Execuția Sony măsurată

O singură încercare nouă, cu limită de 45 s, a reluat întregul bootstrap.
Nu s-au restaurat registre sau checkpointuri în guest. Loaderul și alocările
de laborator precedente sunt reutilizate; contractul de handoff nu este
prezentat ca autentic Sony. Toate opcode-urile kernelului și modificările
definite ale registrelor, flagurilor și memoriei au fost verificate pas cu pas.

| Etapă | RIP care produce #GP | RSP înainte | RSP după livrare |
| --- | --- | --- | --- |
| WRMSR original `C000010F=1` | `FFFFFFFF80A19E0F` | `FFFFFFFF83630FB8` | `FFFFFFFF83630F80` |
| Primul handler, RDMSR `C0000110` | `FFFFFFFF80452014` | `FFFFFFFF83630EA0` | `FFFFFFFF83630E70` |
| Handler imbricat, același RDMSR | `FFFFFFFF80452014` | `FFFFFFFF83630D90` | `FFFFFFFF83630D60` |

Toate trei sunt #GP(0), cu CS `20`, SS `28`, saved RFLAGS `10046` și
destinația originală `FFFFFFFF804B67A0`. Primul RIP salvat rămâne
`FFFFFFFF80A19E0F`. Hardware frame-ul inițial este nemodificat.

În fiecare dintre cele două intrări, codul Sony:

1. Sare la prologul `FFFFFFFF80451FB0` și rezervă `E0` octeți.
2. Salvează tipul software 9 și RAX/RCX/RDX.
3. Execută RDMSR `1DD` la `FFFFFFFF80451FE1` și `1DE` la `FFFFFFFF80451FF9`.
4. Depune valorile observate zero la offseturile `90` și `98` ale propriului frame.
5. Citește `C0000110` și primește un nou #GP.

Bugetul a admis două intrări, apoi s-a oprit înaintea primei instrucțiuni din
a treia. Nu au existat call-uri, RET sau IRETQ în cele 36 de instrucțiuni ale
handlerelor. Nu s-a atins dispatch-ul C, panică sau debugger. Observăm recursie
cu încă `110` octeți de stivă per nouă intrare în acest traseu; epuizarea
ulterioară a stivei nu a fost executată și nu este declarată drept rezultat.

Numărătorile exclud cele trei instrucțiuni MSR care au faultat și cele opt
evenimente REP parțiale. Cele patru citiri legacy MSR s-au retras efectiv.
Nu a fost retrimis sau sărit WRMSR-ul original. Nicio instrucțiune Sony,
condiție de securitate ori valoare MSR privată nu a fost schimbată/inventată.

## Dependența rămasă și pragul userspace

Blocajul imediat este semantica necunoscută a băncii `C0000110–C0000117`.
Static, Sony o copiază în opt sloturi diagnostice înainte de dispatch. Aceasta
arată rolul de consumator, nu definește resetul, enable-ul sau actualizarea
registrelor. Relația cu bitul 0 scris în `C000010F` nu este demonstrată.
Raportul static precedent este reutilizat în `remaining-private-contract.json`.

Ar fi necesare definiții AMD/Sony specifice siliciului sau o captură hardware
autentică, cu proveniență și fără bypass, care să stabilească accesul, valorile
inițiale, activarea și actualizarea acestei bănci. Până atunci #GP rămâne real.
`C000010F=1` rămâne separat problema inițializării originale a CPU.

Nu s-a finalizat nicio rutină nouă de inițializare față de reperul precedent.
Preload, parametrii de boot, PCPU, DPCPU și identificarea CPU au fost reproduse;
`FFFFFFFF80BC9030` încă nu a revenit. Userspace Sony necesită rezolvarea
contractului CPU/handoff, continuarea inițializării și apoi dependențele reale
ale încărcării primului proces. Cele 14.970 relocări în afara PT_LOAD rămân
o problemă separată, iar întreaga zonă de carantină rămâne nemapată.

## Probe și reproducere

- 196 teste Python, inclusiv testele noi pentru checker, dovezi corupte și seria overlay.
- 21 verificări ale istoriei runtime: branch-uri luate/neluate, CALL/RET, #GP și #GP imbricat, INT3, IRET, ICEBP/#DB, per-vCPU.
- Reset complet, migrare cu toate cele cinci valori nenule păstrate unde este cazul și două refuzuri de configurație incompatibilă.
- 92 operații diagnostice reverificate offline; și toate cele cinci MSR legacy testate cu facilitatea dezactivată, strict și legacy.
- Regresiile FS/GS canonicality: patru cazuri; SMP/INIT/TSC: un caz cu reset; privilegii: un caz.
- Boot și userspace Alpine din ISO read-only, două CPU, schedulere/timere și shutdown; niciun disc inscriptibil atașat. Exclusiv regresie x86, nu substitut Sony.
- 1.184 CPUID identice și E820 recapturat/revalidat înainte de entry Sony.
- Verificatorul offline revalidează noua captură și capturile istorice de fault/handler.

Probele inițiale proprii care au eșuat sunt păstrate: ORG greșit în guestul nou,
migrare din `debug` și marker de reset șters de BIOS. Corecțiile au fost făcute
în harness/guest, apoi numai experimentele cu schimbare concretă au fost reluate.
Primele două încercări de suită Python au folosit interpretoare nepotrivite;
comanda documentată de proiect, de mai jos, rezolvă mediul. Niciun eșec al
acestor probe nu a fost prezentat drept execuție Sony.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/prepare_qemu.py
python scripts/verify-globe-lbr.py       # offline, fără QEMU
python -m unittest discover -s tests -v
# Numai pentru un build/probe noi, cu directoare noi:
python scripts/build-amd-lbr.py --output build/amd-lbr-next
python scripts/test-amd-lbr.py --qemu build/amd-lbr-next/qemu-system-x86_64.exe --output build/amd-lbr-next-tests
```

Receipt-ul `execution/attempt-claimed.json` împiedică repetarea aceleiași
încercări Sony. Logurile integrale locale sunt în
`runs/20261116T175926.333037Z-globe700-scalar-handoff`;
copiile comprimate, cadrele, profilele, testele și hash-urile sunt în
`evidence/globe700-lbr`. Manifestul și `preservation.json` verifică fișierele
precedente. Firmware-ul original, kdata, executabilul istoric și `main` sunt
păstrate. Nu s-a făcut push.
