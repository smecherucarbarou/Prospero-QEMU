# Phase 4 — compatibilitate hardware cu programe sintetice

Continuare din `4b39b84e77ddfa95c6a3060099927ea989366278`, pe ramura
`experimental/phase3-boot`. Ramura stabilă `main` rămâne la `613b0e8`.
Această livrare urmează instrucțiunea actualizată: programe proprii, surse
deschise și interfețe documentate. Nu este o validare de compatibilitate PS5.

## 1. Îmbunătățiri efective de cod

Loaderul propriu construiește acum și o mapare cu pagini de 4 KiB, separată de
mapările mari KVA/DMAP. Aliasul virtual `0x100000000` folosește două pagini de
date rezervate chiar în payloadul propriu. Nu utilizează RAM arbitrară sau
regiuni de firmware. Rezervarea tabelelor crește de la nouă la unsprezece pagini,
iar preflight respinge suprapunerea cu blocul de handoff sau stiva.

Payloadul verifică citirea/scrierea prin alias, modifică PTE pentru a indica a
doua pagină fizică și execută `INVLPG`. Datele citite și scrise trebuie să ajungă
în noua pagină. Un control fără invalidare observă traducerea veche în acest
QEMU TCG și trebuie să eșueze explicit. Acesta este un control pentru versiunea
QEMU fixată, nu afirmația că orice procesor fizic trebuie să păstreze un TLB
stale: hardware-ul poate evacua intrări și din alte motive.

Un program de șase octeți, scris de noi în pagina de test, returnează `0x5a17`.
După activarea EFER.NXE și setarea bitului NX din PTE, aceeași execuție produce
#PF, vector 14, cod 17 (`P=1`, `W=0`, `U=0`, `I/D=1`), RIP și CR2
`0x100000000`. Astfel sunt verificate execuția permisă și refuzul ulterior.
Definițiile folosite corespund sursei QEMU fixate, inclusiv `PG_NX_MASK` și
`PG_ERROR_I_D_MASK`; nu au fost inventați regiștri PS5.

Diagnosticul păstrează acum și registrele generale și baza GS din prima ramă
de excepție QEMU. Profilurile pot cere milestone-uri explicite, în ordine,
suplimentar față de exit code, serial și MMIO. Un mesaj lipsă nu devine succes.

## 2. Progres și limite hardware

Progresul acestei etape este în loader, traducerea adreselor și validarea
comportamentului CPU deja emulat de QEMU. Nu am adăugat un model PCI, o
interfață Sony de debug sau semantici UART necunoscute. Testele RAM, LAPIC,
IOAPIC, HPET și Titania existente rămân funcționale. Livrarea nu susține că
aceste teste independente demonstrează inițializarea unui sistem original.

QEMU se reconstruiește prin fluxul existent, cu sursele și patchul TSC din
Phase 3. Binarul și sursele sunt identificate prin SHA-256 în manifestul de
dovezi. Nu a fost necesară înlocuirea componentei CPU sau a backendului Vulkan.

## 3. Teste și reproducere

```powershell
.\scripts\build-qemu.ps1 -Jobs 2
.\scripts\test-phase4.ps1
python scripts/record-phase4.py
```

Suita Phase 4 construiește și pornește exclusiv guesturi independente din sursele
proiectului. Graderul controllerului citește doar loguri salvate.

| Verificare | Rezultat |
| --- | --- |
| Regresii Python/qtest | 58 trecute, fără skip; toate cele 53 anterioare sunt păstrate |
| Boot sintetic | 12 scenarii cu așteptările îndeplinite, plus repetarea unei erori cu aceeași amprentă |
| RAM/Titania/IOAPIC existente | Cazurile pozitive trec; eliminarea perifericului produce eșecul explicit așteptat |
| Traducere 4 KiB / INVLPG | Remaparea și citirea/scrierea în noua pagină sunt verificate |
| Control fără INVLPG | Eșec explicit `translation-stale`, fără fals pozitiv |
| Protecție NX | #PF cu cod 17 și RIP/CR2 la aliasul de 4 GiB |
| Backend Vulkan existent | Toate cele 171 verificări trec; proba originală este păstrată |
| Interfață GPU existentă | Toate cele 27 verificări trec |
| Coada nouă GPU | 22 verificări trecute, transfer real și oprire înaintea comenzilor de după eroare |
| Texturi RGBA8 | 22 verificări trecute pe imagini Vulkan reale, inclusiv padding și invalidarea generației |

Numărul de verificări este evidență de regresie, nu măsură de compatibilitate
cu aplicații originale. Amprentele, comenzile, profilurile, logurile și hashurile
sunt arhivate separat în `evidence/phase4/`; arhivele anterioare sunt păstrate.

## 4. GPU

Coada copiază comenzile la enqueue, are capacitate fixă, returnează prefixul
executat și prima eroare și cere reset explicit înaintea reutilizării. Nu
prezintă o execuție parțială drept tranzacție atomică. Resursele rămân deținute
până la eliberarea explicită prin bridge/backend.

Backendul gestionează acum și imagini Vulkan RGBA8_UNORM 2D: alocare reală,
buget comun cu bufferele, upload/readback cu row pitch verificat, tranziții de
layout și fence-uri, invalidarea mapării și refuzul handle-urilor vechi.
Transferurile sunt limitate la capacitatea staging configurată, cu un singur
mip/layer/sample. Testul de 16×16 păstrează paddingul rândurilor și verifică
și upload după readback. Nu există sampling, shader translator sau rendering.

Nu sunt interpretate comenzi PS5. Nu există încă transport GPU în QEMU, ring
hardware original, GPU MMU original, descriptor de textură original, formate
tile/comprimate sau prezentare. Nu se alocă automat 16 GiB pe host pentru a
simula memoria unificată. Detalii și surse primare: [GPU_SUBMISSIONS.md](GPU_SUBMISSIONS.md).

## 5. Xbox One S

Testul fizic anterior a existat. Raportul salvat conține **448 de poll-uri în
aproximativ 45 de secunde**, dar fișierul de evenimente este gol. Metadata
Bluetooth a indicat anterior o conexiune; aceasta nu este echivalentă cu
detectarea XInput sau cu primirea comenzilor.

Prin urmare, butoanele, triggerele, stickurile și D-pad-ul nu sunt validate
fizic de aceste loguri. Maparea și normalizarea existente sunt păstrate și
testate offline. Graderul nou separă tentativa fizică, detectarea, inputul
efectiv, acoperirea controalelor și emularea unui dispozitiv guest. Captura
nouă nu mai returnează succes doar pentru un eveniment de conectare.
Nu am cerut o reconectare și nu am efectuat un nou poll fizic. Nu este conectat
un dispozitiv HID PS5 în guest.

## 6. Blocaje tehnice

- Nu există un model hardware PS5 complet sau dovadă de compatibilitate
  originală în această suită. Testele folosesc o mașină PC QEMU și programe proprii.
- Semantica interfețelor PS5 specifice, inclusiv perifericele SoC și serviciile
  proprietare, necesită documentație autorizată; nu este înlocuită cu succes fictiv.
- GPU-ul nu are decoder de pachete originale, traducere de shader, sampling,
  mai multe cozi sau gestionare completă de rezidență/evacuare.
- Comportamentul la device loss și timeout este propagat, dar nu a fost provocat
  fizic în testele GPU. Nu este declarată recuperare de la o astfel de eroare.
- Lipsesc evenimente fizice XInput în captura disponibilă; acest lucru nu
  stabilește cauza în controller, Bluetooth sau driver și nu blochează dezvoltarea.

## 7. Lucrări excluse după actualizarea limitelor

Fluxul anterior de integrare a unei imagini proprietare nu este continuat de
suita curentă. Sursele experimentale și instantaneele intermediare au fost
păstrate local, sub `research/deferred-phase4/` și în directoarele ignorate de
build/run, fără includere în commit sau în dovezile de validare ale livrării.
La verificarea după instrucțiunea nouă nu mai exista un proces QEMU activ de acel
tip. Nu au fost reluate astfel de experimente după actualizarea limitelor.

Nu au fost implementate operații de ocolire DRM, decriptare, extragere de chei,
secure boot, exploatare sau descărcare/distribuire de binare proprietare în
fluxul actual. Fișierele originale deja existente sunt păstrate.

## 8. Git

Commitul livrării este cel indicat în răspunsul final. Se poate identifica și cu
`git log -1 --format=%H -- docs/PHASE4_REPORT.md`; hashul nu poate fi inclus în
propriul conținut fără a se schimba. Nu este efectuat push. `main` și binarul
stabil păstrat local nu sunt înlocuite.
