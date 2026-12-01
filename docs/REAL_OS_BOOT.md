# Reproducerea bootului Linux real

Din `<repo>`, pe `experimental/phase3-boot`:

```powershell
.\scripts\build-qemu-display.ps1 -Jobs 2
python scripts/real-os.py --prepare-only
.\scripts\test-phase6.ps1 *> build\phase6-all.log
# Doar experimentul OS, fără regresiile grafice/native:
python scripts/real-os.py --qemu build/qemu-display/qemu-system-x86_64.exe
```

Python 3 standard este suficient pentru noul harness. Buildul QEMU și suita
anterioară păstrează dependențele documentate în README. Descărcarea inițială
folosește exclusiv [ISO-ul oficial Alpine 3.24.4](https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/x86_64/alpine-virt-3.24.4-x86_64.iso),
70.254.592 octeți; SHA-256
`157d353f8e54252cad2d9812a0d56bb7fa2231fc154a110e1d180d7480ef8b4f`,
comparat cu [digestul publicat de distribuție](https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/x86_64/alpine-virt-3.24.4-x86_64.iso.sha256).
Fișierul este fixat în `configs/real-os.json`, verificat la reutilizare și
păstrat în `build/phase6/`, exclus din Git. Nu este recompilat kernelul Linux;
se execută binarele distribuite de Alpine. Sursele corespunzătoare sunt
disponibile prin proiectele [Alpine/aports](https://gitlab.alpinelinux.org/alpine/aports)
și [Linux](https://www.kernel.org/).

## Traseul de boot

QEMU 11.0.0 propriu, `pc-i440fx-11.0`, EPYC/TCG multithread, două vCPU și
512 MiB RAM. SeaBIOS instalat pornește CD-ROM-ul IDE. ISOLINUX 6.04 din ISO
primește prin serial eticheta `virt console=ttyS0,115200 loglevel=7` și
încarcă kernelul/initramfs proprii. Nu sunt folosite `-kernel`, trampoline-ul
de referință sau ABI-ul sintetic. Linux inițializează memoria, APIC/SMP și
driverele, apoi Alpine își construiește rootul live în tmpfs, montează
modloop squashfs, pornește init/OpenRC și getty/login. Harnessul se autentifică
local ca root pe mediul live și abia apoi transmite scriptul de verificare.
Guestul nu are NIC, iar QMP și serialul folosesc conexiuni loopback create de
proces, cu porturi efemere. Nu sunt necesare alte conexiuni fizice.

`launch.json` păstrează toate argumentele și hashurile QEMU/SeaBIOS;
`inputs.json` păstrează ISO/config/script/nonce/disc. `qmp-booted.json`
păstrează vCPU, registrele ambelor procesoare, PCI, blocurile și harta fizică.
Nu sunt activate opțiunile CPU experimentale TSC/strict-MSR în acest profil:
se verifică traseul Linux pe facilitățile arhitecturale standard QEMU.

## Ce constituie o probă

- Identitate: `/etc/alpine-release`, uname, cmdline, init PID 1 și OpenRC.
- VM: CR0.PG, CR3, CR4.PAE și EFER.LMA din QMP pe ambele vCPU,
  mapări user-space cu executabilul real și informații de memorie Linux.
- Întreruperi: diferențele contoarelor LOC pe ambele vCPU; ACPI APIC/FACP,
  I/O ports și dmesg complete. Clocksource este consemnat separat.
- Scheduler: patru procese CPU-bound pe două procesoare, timp de execuție și
  timeslice-uri crescătoare, comutări involuntare, executabil `/bin/busybox` și
  evenimente reale `sched_switch` pe ambele CPU. Threadurile kernel sunt
  identificate prin `Kthread: 1`, comparate înainte/după și intersectate cu
  trace-ul schedulerului. Existența unui nume într-un `ps` nu este suficientă.
- Storage: disc raw nou de 64 MiB, serial `PS5LAB-PHASE6`, `virtio-blk-pci`,
  write-cache explicit. Numai imaginea scratch creată exclusiv de harness poate
  fi formatată. Guestul verifică dimensiunea și serialul înainte de mkfs.vfat.
- Root este tmpfs live, iar discul de date este FAT32 montat la `/mnt/phase6`.
  Nu este revendicat un root persistent de pe disc. Un nonce de host și 1 MiB
  aleator produs în guest sunt scrise, sincronizate și citite. Hostul interpretează
  direct FAT32 după închiderea QEMU, verifică nonce-ul și hashul tuturor datelor.
  O a doua pornire a ISO-ului montează același disc fără reformatare și trebuie
  să producă același hash. QMP blockstats și `/proc/diskstats` susțin proba.
- Controlul negativ pornește același OS fără discul VirtIO. OS-ul pornește,
  însă proba storage raportează explicit `missing-block-device`; aceasta este
  o așteptare de eșec îndeplinită, nu un al treilea succes storage.
- Oprire: unmount, `poweroff` normal prin init/OpenRC, mesaj Linux `Power down`,
  eveniment QMP cu `guest=true,reason=guest-shutdown` și stare `shutdown`.
  `-no-shutdown` păstrează emulatorul pentru observarea stării finale; hostul
  trimite apoi QMP `quit`. Acesta este un eveniment separat și QEMU iese cu 0.

Kernel tracing folosește un ring de 256 KiB per vCPU; nu se pretinde păstrarea
fiecărui fork după wrap. Execuția workerilor și a threadurilor este confirmată
prin delte și evenimentele păstrate. `schedstat` este interpretat conform
[documentației kernelului](https://docs.kernel.org/scheduler/sched-stats.html),
iar câmpurile proceselor conform [procfs](https://docs.kernel.org/filesystems/proc.html).
Comportamentul PC este documentat în sursa QEMU fixată,
`docs/system/target-i386-desc.rst.inc`, `hw/block/virtio-blk.c` și `hw/i386/pc_piix.c`.

## Limite și păstrarea probelor

Fiecare boot are maximum 180 s până la completarea scriptului și până la
16 MiB per log monitorizat, plus intervale limitate pentru handshake și oprire.
Un eșec salvează starea CPU/QMP când este disponibilă și închide numai procesul
copil deținut. Serialul brut este păstrat; arhiva guest este decodată strict,
cu nume simple, fără linkuri/path traversal și dimensiuni limitate.
ISO-ul, imaginile de disc și executabilele rămân local în directoarele ignorate.
Datele aleatoare și nonce-ul fac rulările observabil diferite; rezultatul și
comenzile sunt reproductibile, nu timestampurile sau întregul transcript.

`evidence/phase6/manifest.json` leagă sursele, hashurile, regresiile și probele
selectate. `runs/` păstrează și încercările eșuate. Niciun rezultat Linux,
VirtIO, FAT32 sau PC ACPI nu demonstrează hardware, storage ori software PS5.
