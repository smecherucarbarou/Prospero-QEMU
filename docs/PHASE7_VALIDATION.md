# Phase 7 — build, probe și comparație read-only

Din `<repo>`, în PowerShell:

```powershell
.\scripts\build-qemu-display.ps1 -Jobs 2
.\scripts\test-phase7.ps1 *> build\phase7-all.log
# Numai noua probă hardware:
python scripts/test-msr-canonical.py --qemu build/qemu-display/qemu-system-x86_64.exe
# Compară doar loguri/artefacte deja arhivate; nu pornește QEMU:
python scripts/compare-boot-traces.py evidence/phase7/comparison-inputs.json --output build/boot-comparison.json
```

Buildul aplică overlay-urile 0001 și 0002 peste sursa QEMU fixată la
`98b060da3a4f92b2a994ead5b16a87e783baf77c`. Prepararea verifică patchurile
aplicate, nu resetează checkoutul și refuză modificări incompatibile.
Buildul SDL/pixman este separat de executabilul headless păstrat.
Nu s-au modificat source/config pentru graphics, Vulkan sau XInput.

## Corecția arhitecturală

În `helper_wrmsr`, înainte de atribuirea FS.base, GS.base sau KernelGSbase,
modul `x-ps5lab-strict-msr=on` cere ca valoarea să fie sign-extension la
lățimea virtuală implementată de CPU, dată de `cpu_x86_virtual_addr_width`.
O valoare necanonică produce #GP(0) și lasă registrul vechi intact.
Implicit modul strict rămâne oprit. Nu se adaugă stare nouă de migrare și nu se
declară migrare/SVM/WHPX sau compatibilitate SoC validate.

Regulile FS/GS/KernelGS pentru CPU AMD sunt documentate în
[Family 17h OSRR 56255 rev. 3.03, pp. 120–121](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf).
Lățimea de 48 biți a acelui model este la p. 25. Separarea canonicalității CPU
de paging-ul curent și cazul 57-bit sunt descrise în
[Intel SDM changes, Linear-address pre-processing](https://cdrdv2-public.intel.com/835748/252046-sdm-change-document.pdf).
Profilul `EPYC,+la57` este o probă experimentală QEMU, nu un CPU PS5.
Nu se extinde regula la LSTAR/CSTAR, TSC_AUX sau MSR-uri platformă cu semantici
insuficient stabilite în acest experiment.

`guest/boot/msr-probe.asm` folosește loaderul propriu neschimbat. Pentru fiecare
din cele trei MSR-uri testează zero, maximul jumătății inferioare canonice,
minimul jumătății superioare canonice, all-ones și cele două valori de lângă
gaura necanonică. IDT-ul propriu primește #GP, verifică error code 0 și RIP-ul
exact al instrucțiunii de test, apoi sare peste acea instrucțiune. Nu este
modificat vreun program terț sau check de securitate.

Citirea după #GP trebuie să întoarcă ultima valoare validă, iar bazele valide
sunt folosite efectiv în operanzi `[fs:0]`/`[gs:0]`. Două `SWAPGS` trebuie să
selecteze markerul celuilalt alias și să restabilească markerul inițial.
Guestul publică mailbox-ul fizic la `0x90200`, apoi păstrează starea până la ACK.
Hostul oprește vCPU, citește descriptorul și toate cele 18 înregistrări prin
qtest, verifică limitele și valorile, apoi permite exitul. #GP/RIP/index/value,
lățimea CPU și șase cadre QEMU #GP(0) trebuie să coincidă cu mailbox-ul.
Timeoutul este 15 s, trace-ul este limitat la 16 MiB, iar exitul trebuie să fie
33 pentru succes, respectiv 35 pentru controlul vechi eșuat explicit.

Există patru cazuri: EPYC strict/48, EPYC-Rome strict/48, EPYC+LA57 strict/57 și
EPYC legacy. Ultimul trebuie să expună explicit prima scriere invalidă acceptată,
fără #GP; nu este un caz de compatibilitate reușită. Proba A/B inițială rulează
aceiași octeți loader/kernel pe copia executabilului Phase 6:

```powershell
# Copia locală păstrată are hashul exact al executabilului Phase 6.
python scripts/test-msr-canonical.py --baseline --qemu build/phase7-baseline/qemu-system-x86_64.exe
```

Fișierele `.bin` și executabilele rămân în directoarele ignorate. Hashurile lor,
comenzile NASM/QEMU, logurile brute, mailbox-ul decodat și transcriptul qtest
cu citirea fizică sunt în `evidence/phase7/msr/`.

## Comparatorul de boot

Manifestul `ps5lab-boot-comparison-v1` fixează pentru fiecare intrare tipul,
directorul, consola și hashul fiecărui fișier de coroborare. Sunt refuzate
hashuri diferite, căi în afara directorului, fișiere prea mari și origini
necunoscute. Un manifest este o declarație de provenance, nu o semnătură
criptografică care autentifică emitentul logului.

Tipurile implementate:

- `reference-log`: numai observații text și erori cu număr de linie. Un banner,
  „Device configuration finished”, numele unui filesystem sau al unui thread
  nu pot deveni singure milestone-uri funcționale verificate.
- `experimental-archive`: metadate istorice cu nouă pași debugger contigui,
  source-bytes-match consemnat și efectul BDA 0000→3412. Acest lucru coroborează
  numai entry-ul istoric; nu reexecută imaginea și nu verifică sistemul Sony.
  Primul #GP/MSR și cadrele ulterioare sunt păstrate separat.
- `synthetic-run`: verifică din nou markerii ordonați, exitul raportat, consola
  independentă, Titania și trace-ul MMIO ale payloadului propriu. Nu promovează
  rezultatul la scheduler, root sau user-space OS.
- `real-os-run`: revalidează artefactele Phase 6 pentru identitate, registre,
  ACPI/PCI, threaduri, scheduling, filesystem/I/O și shutdown QMP. Rezultatul
  este limitat la Alpine pe PC standard; raportul de host readback al datelor
  rămâne o probă înregistrată, nu o citire nouă de disc făcută de comparator.

Se raportează separat observații printate, eșecuri, excepții/frontieră terminală,
milestone-uri coroborate și ultimul milestone de execuție coroborat. Pentru
fiecare pereche se arată categoriile printate comune, diferențele de dovezi și
hashul QEMU comun/diferit/necunoscut. Nu se deduce echivalență sau regresie din
comparația unor origini diferite. Rezultatul JSON păstrează toate referințele
la fișiere/linie/hash; nu lansează procese guest, GDB sau scripturi de referință.

`record-phase7.py` arhivează doar rulările reușite deja existente și logurile
selectate, revalidează artefactele și produce manifestul/comparația. Intrarea
istorică este selectată explicit și poate fi indisponibilă pe un checkout nou;
comparatorul livrat se reproduce autonom cu intrările deja curățate din
`evidence/phase7`, fără a avea nevoie de o imagine proprietară.
