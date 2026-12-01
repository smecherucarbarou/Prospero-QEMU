# Phase 5 — primul framebuffer vizibil în QEMU-ul propriu

Continuare din `08cb86fac1215263c59204670730f373b51bda6a`, pe
`experimental/phase3-boot`. `main` rămâne la `613b0e8`. Sunt folosite doar surse
autorizate, guestul propriu și pixeli sintetici.

## Rezultatul verificat

**Da, fereastra grafică QEMU funcționează și afișează pixeli produși de guest.**
Buildul inițial oferea numai `-display none`. Am construit separat QEMU 11.0.0
cu SDL și pixman, păstrând executabilul headless existent. Guestul propriu
enumeră dispozitivul PCI `bochs-display`, configurează framebufferul și desenează
direct text, indicatoare de progres și bare de culori.

Fereastra `QEMU (PS5LAB Framebuffer-0)` a fost observată prin Computer Use la
etapa 3/3. Captura include cele trei indicatoare verzi și barele RGB. Această
dovadă este separată de captura internă QMP și este legată de PID-ul și hashul
executabilului rulat. Fereastra de test s-a închis după intervalul limitat al
demonstrației; se poate redeschide cu comanda din documentație.

Capturi: `evidence/phase5/window/qemu-window.jpg` și cadrele PNG în directorul
aceleiași rulări. Raportul combinat este `window-verification.json`.

## Implementare și verificarea pixelilor

- Driver guest PCI cu descoperirea BAR-urilor și citirea înapoi a configurației.
- Renderer x86-64 propriu și glyphuri 5x7, fără o imagine de ecran injectată de host.
- Format BGRX8888 little-endian și stride verificat, inclusiv padding santinelă.
- Trei cadre distincte, cu secvență/ACK, SFENCE și păstrarea cadrului până la ACK.
- Checksum calculat de guest, readback fizic și comparație byte cu byte între
  pixelii vizibili din VRAM și scanoutul QEMU.
- Serial și debugcon concordante, plus diagnostic CPU și eșec explicit când
  dispozitivul de afișare lipsește.

La 640×480 este folosit stride 2624, iar la 800×600 stride 3200. Ambele trec
verificarea completă a pixelilor; fereastra SDL a fost verificată vizual la
640×480. Eliminarea perifericului produce eșecul guest așteptat, nu un fals
succes sau doar un timeout.

## Integrarea Vulkan

**Parțială și verificată:** cadrul final real din guest este convertit BGRX→RGBA8,
încărcat într-o imagine Vulkan folosind backendul existent, sincronizat prin
fence și citit înapoi. Rezultatul trebuie să coincidă byte cu byte cu pixelii
guestului. Au fost verificate 1.228.800 de octeți vizibili la 640×480 și
1.920.000 la 800×600, cu eliberarea resurselor.

Prezentarea ferestrei rămâne SDL/pixman. Nu există un swapchain Vulkan în QEMU,
integrare zero-copy sau interpretare de comenzi grafice PS5. Acesta este un
consumator Vulkan al datelor framebufferului, nu o dovadă de randare PS5.

## Comparația cu R0nov4

Rezultatul independent al proiectului de referință nu este atribuit emulatorului
nostru. Configurația sa și sursele fixate la
[`429fe62d1f611f09a925354ab17f5ef65e1786bd`](https://github.com/R0nov4/ps5-kernel-qemu/tree/429fe62d1f611f09a925354ab17f5ef65e1786bd)
au fost analizate static; nu am pornit aici kernelul sau executabilele sale.

| Aspect | Referință | Testul nostru grafic |
| --- | --- | --- |
| Mașină / CPU | PC, EPYC, TCG, opt vCPU, 2 GiB | PC QEMU propriu, EPYC, TCG, un vCPU, 768 MiB |
| Guest | Kernel patchuit și trampoline cu stare pregătită | Program x86-64 scris independent și loaderul propriu |
| Ieșire | Debugcon, configurație cu `-display none` | Memorie framebuffer PCI, scanout și fereastră SDL |
| Milestone | Rezultatul independent până la SceSwapper | Progresul guestului sintetic, trei cadre verificate |
| GPU original | Milestone-ul de kernel nu îl demonstrează | Nu este emulat; sunt folosite interfețe QEMU documentate |

Copia locală a referinței conține modificări independente în configurație/loguri
și un fișier local de imagine. Nu le-am resetat sau executat. Vechiul audit
respingea orice worktree modificat și bloca suita, deși testele proprii treceau.
Auditul citește acum obiectele Git ale reviziei fixate și scrie rezultatul nou în
`build/reference-comparison.json`, păstrând arhivele istorice. Un test cu un
repository sintetic verifică explicit că modificările locale sunt păstrate.

## Regresii și diagnosticarea controllerului

Pe noul executabil grafic au trecut **63 de teste Python/qtest**, fără skip,
inclusiv cele 58 anterioare. Au trecut și cele 12 scenarii existente de boot,
repetarea cu aceeași amprentă a unei erori, testele UART/IOAPIC și controalele
de eliminare a perifericelor. Verificările native existente rămân verzi:
171 pentru backend, 27 pentru bridge, 22 pentru coadă și 22 pentru texturi,
plus proba Vulkan originală.

Testele grafice noi verifică două rezoluții și controlul fără display. Dovada
ferestrei reale este consemnată separat. Comenzi, hashuri și rezultate complete:
`evidence/phase5/manifest.json`.

Testul fizic Xbox One S anterior a existat, dar cele 448 de poll-uri în circa
45 de secunde nu au produs evenimente XInput. Verificarea Windows pasivă actuală
arată controllerul memorat/autentificat, deconectat în cache, fără gamepad Raw
Input. DLL-ul XInput se leagă, dar sloturile nu au fost interogate. Metadata
Bluetooth nu dovedește input și nu stabilește cauza defecțiunii.

`controller-diagnostics.py` este acum pasiv implicit; interogarea sloturilor
necesită opțiunea explicită pentru un test fizic autorizat. Nu am cerut
reconectarea și nu am efectuat un nou poll fizic. Nu există input PS5 în guest.

## Blocaje și reproducere

Pentru compatibilitate grafică PS5 lipsesc modelul GPU/SoC original, mapările și
rezidența GPU, protocolul de comenzi, descriptorii și formatele tile/comprimate,
traducerea shaderelor și sincronizarea hardware originală. Un framebuffer PCI
standard și transferurile Vulkan nu suplinesc aceste componente.
Nu au fost implementate bypassuri DRM, decriptare sau acces la secrete.

```powershell
.\scripts\build-qemu-display.ps1 -Jobs 2
.\scripts\test-phase5.ps1
python scripts/graphics.py --display sdl --hold-seconds 600
```

Detalii de interfață, build și limite: [GRAPHICS.md](GRAPHICS.md).
Hashul commitului livrat apare în răspunsul final și poate fi identificat cu
`git log -1 --format=%H -- docs/PHASE5_REPORT.md`. Nu este efectuat push.
