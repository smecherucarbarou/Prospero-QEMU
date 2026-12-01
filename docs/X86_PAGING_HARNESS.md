# Diagnosticul de paginare x86-64

Runnerul lansează un proces QEMU TCG cu un singur vCPU pentru fiecare caz NASM. Fiecare proces are propriul director de rulare și propriile alocări sintetice. O rulare salvează configurația, datele de test, registrele, tabelele fizice înainte și după acces și logul excepțiilor QEMU.

```powershell
python scripts/run-paging-harness.py run --qemu build/globe-sony-msr/qemu-system-x86_64.exe
python scripts/run-paging-harness.py run --qemu build/qemu-upstream/qemu-system-x86_64.exe --case large-1g
python scripts/run-paging-harness.py inspect runs/paging-integration-validated/cross-readonly/snapshot.json
```

Rapoartele confirmă dacă instrucțiunea urmărită s-a finalizat. Verificarea folosește adresa următoarei instrucțiuni sau cadrul excepției împreună cu logul QEMU. Guestul verifică `CPUID.PDPE1GB` înainte de accesul de 1 GiB. Dacă funcția lipsește, cazul este raportat ca omis.

## Verificarea loaderului Globe

```powershell
$env:PYTHONPATH = '<venv>/Lib/site-packages'
python scripts/run-globe-preload-once.py --paging-audit
python scripts/run-sony-msr-experiment.py --paging-audit
python scripts/verify-globe-paging-frontier.py
```

Primele două comenzi compilează loaderul local și verifică tabelele pregătite, în modul de preflight. Opțiunea generează `paging-audit.json` cu rezervările, intervalele RAM, atributele mapărilor și găurile declarate. Auditul verifică toate intrările accesibile din CR3 și compară rezultatul cu alocările PT_LOAD, stiva, DPCPU, mediul de boot, preload și descriptorii EFI derivați din E820.

Ultima comandă folosește arhivele GDB și QMP, copia tabelelor fizice și fișierele inițiale din directorul rulării originale. Opțiunea `--run-dir` permite indicarea fișierelor aceleiași rulări după mutare.

## Rezultate

- QEMU 11.0.0 a trecut 12/12 cazuri pe buildul proiectului și 12/12 pe buildul upstream. Printre ele se află paginile de 2 MiB și 1 GiB, NX, protecția la scriere, pagina absentă, accesul la granița dintre pagini, schimbarea CR3 și `INVLPG` după înlocuirea sau ștergerea unei intrări. Rezultate QEMU (`evidence/paging-integration/qemu-cases.json`, excluded local research artifact)
- În captura Sony, instrucțiunea de la `0xFFFFFFFF808C483F` urma să citească opt octeți de la `0xFFFF80000009B6C4`. Intrarea `PML4[256]` de la PA `0x200800` are valoarea zero. Modelul prezice vectorul 14 cu codul 0, iar captura se încheie înaintea instrucțiunii. Cele 117 diferențe dintre tabelele de la lansare și cele capturate sunt actualizări compatibile cu biții Accessed și Dirty. Comparația capturii (`evidence/paging-integration/frontier.json`, excluded local research artifact)
- Cele două preflighturi au confirmat 17.624 mapări de 4 KiB în 41 de pagini de tabele. Blocul MPBS original sau producătorul său verificat, adresa fizică și maparea necesară înainte de `pmap` rămân de stabilit. Valorile istorice verificate separat sunt 15.842 instrucțiuni în modul strict și 17.280 cu modelul MSR experimental. Validare (`evidence/paging-integration/validation.json`, excluded local research artifact)
