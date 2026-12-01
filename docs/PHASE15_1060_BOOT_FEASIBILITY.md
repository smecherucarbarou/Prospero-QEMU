# Faza 15 — fezabilitatea unui boot autentic 10.60

**NO-GO pentru execuția unui component de boot Sony 10.60 cu dovezile actuale.**
Nu am pregătit un launcher speculativ și nu am transferat adrese, date live,
slide-uri sau structuri din 13.60. Progresul este extragerea și analiza statică
a firmware-ului, nu progres de boot.

## Condiții verificate și lipsuri exacte

| Cerință | Dovezi 10.60 | Verdict |
| --- | --- | --- |
| Kernel principal complet și în clar | Segmentul ID 0x5 are 30.769.152 bytes, hash și backing verificate, dar este opac; fără header ELF/SELF sau segmente de încărcare identificabile | Nu există kernel principal în clar demonstrat |
| Entry principal verificabil | Niciun entry din kernel.bin; 0x400080 aparține headerului updatemode.self, nu kernelului | Lipsește |
| Loader original și handoff | Sunt nume publice de secure-loader, firmware-uri auxiliare și metadata MBR Sony; nu există executabil de loader în clar cu ABI documentat | Lipsește contractul |
| CPU și registre | Headerele SELF indică 644 imagini x86-64 și un kernel EAP ARM32 | ISA nu furnizează CR0/CR3/CR4/EFER, segmente, GS/KernelGS, stive sau starea originală de entry |
| Memorie | Două exFAT accesibile, toate clusterele alocate prezente, extents și checksumuri verificate | Layoutul de filesystem nu este harta RAM fizică/virtuală a bootstrapului |
| Parametri de boot | index.dat confirmă release 0x10600006 și builduri; version_name.xml indică prefix 25.01 | Nu descriu registrele, metadata preload, modulep/physfree sau entry ABI |
| Segmente încărcabile | PT_LOAD se pot citi în headerele SELF | Payloadurile rămân declarate criptate; offseturile ELF nu se aplică direct fișierului SELF |
| Servicii/security | Sunt SELF-uri, certificate și containere etichetate secure-loader | Interfața originală de încărcare/verificare și serviciile necesare nu sunt furnizate de aceste headere |
| Sistem de operare | Există fișiere de sistem, servicii VSH, biblioteci și resurse | Prezența lor nu stabilește root device, lanțul de inițializare sau serviciile funcționale |
| Runtime/resume | Fișierul este pachet de update transformat, nu checkpoint | Nu conține checkpoint CPU/memorie/per-CPU/platformă documentat |

**EAP nu oferă o alternativă pentru kernelul principal:** eap/eap_kernel.ebin
este SELF cu ELF32 ARM în header, entry `0xc000202c`, trei PT_LOAD și segmente
declarate criptate. Acesta nu poate fi tratat ca payload amd64 al QEMU-ului
actual sau ca dovadă de inițializare Sony principală. Nu am început alt experiment ARM.

updatemode.self este un SELF x86-64 cu entry din header `0x400080`, tip ELF
`0xfe00`. SceSysCore.elf și SceShellCore.elf sunt tot SELF, cu entry din metadata
`0x80`; aceste valori nu stabilesc load bias, dependențele, starea CPU sau un ABI
autonom. Nu am produs ELF-uri cu payload de zero, nu am copiat headerul într-un
fișier fals „decriptat” și nu am executat instrucțiunile protejate.

## Comparație cu fazele 13/14

| Aspect | PUP 13.60 existent | Captura live 13.60 | Inputul 10.60 actual |
| --- | --- | --- | --- |
| Natură | SLB2 exterior și prefix PUP accesibile; header extins protejat | RAM live parțială, 103.546.880 bytes | PUP intern cu header extins și fluxuri accesibile, două exFAT |
| Versiune | Hash/size potrivite cu XML arhivat | Metadata, stringuri și cod | Două index.dat cu release 0x10600006 și releases/10.60; prefix 25.01 |
| Componente | Nu puteau fi enumerate din tabela protejată | Text/data live, fără distribuție completă a sistemului | 34 segmente, 8.050 fișiere materializate, inclusiv părinți și conținutul lor |
| Cod principal executabil | Nerecuperat | 105 instrucțiuni originale executate anterior, apoi #GP | Kernel-labelled payload opac; zero instrucțiuni 10.60 executate |
| Stare originală de loader | Necunoscută | Necunoscută; date live selectează un consumator GS prematur în experiment | Necunoscută; un update nu furnizează automat starea inițială |
| Checkpoint | Nu | Incomplet, obiecte externe și CPU lipsă | Nu |
| Fezabilitate actuală | NO-GO | NO-GO pentru cold boot/resume autentic | NO-GO |

10.60 oferă **mai multe componente accesibile pentru analiză statică** decât
PUP-ul 13.60 protejat. Nu oferă dovezi mai bune pentru execuția kernelului decât
captura live al cărei cod original a fost deja urmărit. Niciun byte din 10.60
nu este folosit pentru repararea celor 688 pagini ale capturii 13.60.

## Compatibilitatea QEMU existentă

Am revăzut implementarea Titania TX, configurațiile de boot, overlay-urile CPU
și ledgerul hardware. QEMU oferă x86-64 EPYC/TCG, mecanisme standard de paging,
TSC/MSR strict, segmente, SMP și CPL3 testate, plus un model experimental limitat
de TX Titania. Acestea sunt mecanisme reale, dar nu o implementare completă PS5.

Nu există implementări verificate ale lanțului original de boot, ale serviciilor
secure processor/mailbox, controllerelor Sony și root storage, ale topologiei
SoC, ale GPU-ului PS5 sau ale întregii interfețe Titania. Firmware-ul Titania
extras nu documentează singur protocoalele necesare. Registrele MMIO din ledgerul
13.60 nu sunt declarate automat corecte pentru 10.60.

Nu a fost demonstrat un defect arhitectural standard în această fază. Nu am
modificat QEMU și nu am inventat răspunsuri hardware. Testele CPU anterioare și
qtesturile curente nu demonstrează compatibilitate cu ABI-ul Sony absent.

## Următorul pas productiv

Păstrăm inventarul, extents, hashurile și headerele SELF ca bază verificabilă
pentru analiză statică. Pentru a reconsidera execuția este necesar un pachet
**autorizat, cu proveniență și integritate verificabile**, care furnizează:

1. kernelul principal și loaderul necesar în formă efectiv încărcabilă, cu
   segmentele reale și entry-ul corespunzător exact buildului 10.60;
2. contractul original/verificabil de handoff: parametri, metadata, memmap,
   registre, stive, paging și contextul GS/per-CPU necesar;
3. documentația și artefactele platformei/serviciilor necesare la acel entry.

O cale de resume ar cere în schimb un checkpoint coerent și o interfață
documentată; acesta nu poate fi fabricat din update și headere.

Nu recomand decriptarea componentelor rămase, extragerea de chei, patchuri CFI,
relaxarea faulturilor sau forțarea unui entry cu stare inventată. Cu limitele
autorizate ale acestei faze, recomand **oprirea căii de boot speculativ 10.60**
până la obținerea inputurilor și contractului necesare. Nu a fost identificată
aici o interfață publică documentată care să livreze întregul pachet lipsă.
