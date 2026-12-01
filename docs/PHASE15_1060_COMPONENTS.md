# Faza 15 — componentele firmware 10.60

Inventar: **8,050 fișiere**, **4,947,760,653 octeți** materializați separat în `research\firmware-1060`. Totalul include containerele, fluxurile stocate și fișierele din ele; nu reprezintă bytes unici sau un kernel mai complet. Originalul rămâne neschimbat.

firmware-components.json (`evidence/phase15/firmware-components.json`, excluded local research artifact) păstrează pentru fiecare fișier calea relativă, părintele, offsetul sau lista de extents, transformarea, dimensiunea, SHA-256, formatul, starea verificabilă a protecției/comprimării și metadata executabilă disponibilă. Nu include conținutul fișierelor. Toate binarele extrase rămân ignorate de Git.

## Segmentele PUP

Tabelul PUP are 34 descriptoruri de 32 bytes la offset 0x20. Partea header are 1.488 bytes, partea hash 3.648; primul segment începe la 0x1410. ID-urile și numele sunt etichetele uneltei publice fixate în sources.json, nu autentificarea conținutului. Indicii disting tabelele de date cu același ID.

| Index / ID | Offset original | Bytes stocați → extrași | Componentă / format | SHA-256 extras |
| --- | --- | ---: | --- | --- |
| 0 / 0xf02 | `0x1410` | 4096 → 4096 | `special/seg-000-id-f02-watermark-or-signature.bin` / opaque/unsupported | `ad7facb2586fc6e966c004d7d1d16b024f5805ff7cb47c7a85dabd8b48892ca7` |
| 1 / 0x2 | `0x2410` | 160 → 160 | `tables/seg-001-id-002-block-table.bin` / opaque/unsupported | `cf46c78de3f518a8d86cce8f3aea6737d903a7f47db382b36680a3b0f80d9337` |
| 2 / 0x1 | `0x24b0` | 624448 → 1816959 | `components/seg-002-id-001-eula.xml` / XML | `4d55815e7b6710b36adac5d17fac25a8b7d84a93ea1c2369effa9fc2784502bb` |
| 3 / 0x4 | `0x9abf0` | 40 → 40 | `tables/seg-003-id-004-block-table.bin` / opaque/unsupported | `407652aaf6fd1ef4b0bc42949b427cf62ae72718df1c1667062109d8eb5d662e` |
| 4 / 0xc | `0x9ac18` | 96 → 134 | `components/seg-004-id-00c-version_name.xml` / XML | `8140b4aae0e2334cc4be6692ed24d0a59291cfd41581bbb9cd6f350da866c1ba` |
| 5 / 0x6 | `0x9ac78` | 320 → 320 | `tables/seg-005-id-006-block-table.bin` / opaque/unsupported | `4c998458effe93e6c0e97b0f7722c4ce38e3363307911aaad4f885bf4a45fd54` |
| 6 / 0x16 | `0x9adb8` | 4842961 → 4842961 | `components/seg-006-id-016-font.zip` / ZIP | `06205a90a0ff022bee556569ef8d7cf1bf14533f63594f28a96a0bb1012ad46e` |
| 7 / 0x8 | `0x539389` | 736 → 736 | `tables/seg-007-id-008-block-table.bin` / opaque/unsupported | `dc63e95495342beacbbe0f141d989a9ebf7c669fb17bc55a1e2fa53be73ed9e3` |
| 8 / 0x2 | `0x539669` | 11776804 → 11776804 | `components/seg-008-id-002-updatemode.self` / Sony SELF | `895a981e455ebd21c6bded33eeb8a9f7ab33197758bee82f91e6265c48dbc929` |
| 9 / 0xf | `0x107498d` | 131 → 424 | `components/seg-009-id-00f-bd_firm_info.json` / JSON | `cb9520149bf25b92838b4ef460f118fb88ad6f052ab13b08d0095e5ab962bac9` |
| 10 / 0x11 | `0x1074a0d` | 240128 → 240128 | `components/seg-010-id-011-floyd_salina_c.bls` / SLB2 | `65c51aa8990f1cac3ce1fa6aab4350f44c1c099f3b47336f2bc105f06ac5eff0` |
| 11 / 0x10 | `0x10af40d` | 475836 → 476160 | `components/seg-011-id-010-emc_salina_c.bls` / SLB2 | `b733a84569c71a4e6268184e606377eadd3e465c46659c756c66a1f2fd854730` |
| 12 / 0x12 | `0x11236bd` | 47616 → 47616 | `components/seg-012-id-012-usb_pdc_salina_c.bls` / SLB2 | `cdb7d84b0fdceb57f168b53858d31127d3d80a9d6c43bf855b90ba6003d891da` |
| 13 / 0x14 | `0x112f0bd` | 475836 → 476160 | `components/seg-013-id-014-emc_salina_d.bls` / SLB2 | `833555b1026ce7ae60ba7026d95614c22ba510855d668a32449e535b1cfd4402` |
| 14 / 0x4 | `0x11a336d` | 512 → 512 | `components/seg-014-id-004-mbr.bin` / Sony-labelled disk metadata | `49ad72e3722d7d194a7ae82fdfa5591a3d932289a53bbccc7d364e8f6939b4c9` |
| 15 / 0x10 | `0x11a356d` | 1888 → 1888 | `tables/seg-015-id-010-block-table.bin` / opaque/unsupported | `44e6cf77de1ea6300870842e3a6b0b3c4e0fa91f170f2e4414afc094e63e7a16` |
| 16 / 0x5 | `0x11a3ccd` | 30769152 → 30769152 | `components/seg-016-id-005-kernel.bin` / opaque/unsupported | `d8d505a12a440f43616d0c5251f2d2886d89834b4d6a62c15b3e386ab9b544fd` |
| 17 / 0x12 | `0x2efbccd` | 40 → 40 | `tables/seg-017-id-012-block-table.bin` / opaque/unsupported | `cfff157b83b67255dda752bc3303169467a80cee9fa858e7ecee12a6cb17a062` |
| 18 / 0xe | `0x2efbcf5` | 350160 → 358400 | `components/seg-018-id-00e-eap_kbl.bin` / opaque/unsupported | `f91009fc00f3a5161cbff34057cc0fc2f6adb72360a111055e35adceacabcb0c` |
| 19 / 0x14 | `0x2f514c5` | 40 → 40 | `tables/seg-019-id-014-block-table.bin` / opaque/unsupported | `5122c29f371951641c242a76844005823911917f7f576679e3f3ca8e7dcbe108` |
| 20 / 0x15 | `0x2f514ed` | 350176 → 358400 | `components/seg-020-id-015-eap_kbl_2.bin` / opaque/unsupported | `79fb1e760e625a763249e917ba7cfb0d420e1e96e97374486f82f8a8dd4fb2b1` |
| 21 / 0x16 | `0x2fa6ccd` | 1640 → 1640 | `tables/seg-021-id-016-block-table.bin` / opaque/unsupported | `c6110ad07f5c0405810e00fc8f3348bde145a9b211337aa22fcaf79af2e6aecd` |
| 22 / 0xb | `0x2fa7335` | 21132448 → 21249024 | `components/seg-022-id-00b-titania.bls` / SLB2 | `1c6493acec18c3c8895c1406b3e170a05c9bdefa668ae65ab3c5034fe073ee60` |
| 23 / 0x103 | `0x43ce7d5` | 442928 → 442928 | `components/seg-023-id-103-oberon_sec_ldr_c.bin` / Secure-loader-labelled container (unsupported) | `d9de8b64e53bcb27a63e5bc440ea4301a5bcab85d1f91fee55a2c8572e730543` |
| 24 / 0x104 | `0x443aa05` | 443264 → 443264 | `components/seg-024-id-104-oberon_sec_ldr_d.bin` / Secure-loader-labelled container (unsupported) | `ccd66102963223d8d038831130067ee19a0428de21eacbc3a883cbcf11011a51` |
| 25 / 0x105 | `0x44a6d85` | 442256 → 442256 | `components/seg-025-id-105-oberon_sec_ldr_e.bin` / Secure-loader-labelled container (unsupported) | `e3168a6e16930fd8d051e15645cdc7489941c98b506139678999d2f8f96e20dd` |
| 26 / 0x106 | `0x4512d15` | 443264 → 443264 | `components/seg-026-id-106-oberon_sec_ldr_f.bin` / Secure-loader-labelled container (unsupported) | `a99f52199e378768a2085ac5eaf107053af08d1d77dccc87126fbfac7cef7858` |
| 27 / 0x107 | `0x457f095` | 442256 → 442256 | `components/seg-027-id-107-unknown.bin` / Secure-loader-labelled container (unsupported) | `a18cc3cce91b8d2ef8142508bf9045342cba9e918182459700df18f3e0148d1f` |
| 28 / 0x1d | `0x45eb025` | 120 → 120 | `tables/seg-028-id-01d-block-table.bin` / opaque/unsupported | `9534cc8ec6f1917d5094d508b6bbc79a319670b333d364faca2c33a62fd84126` |
| 29 / 0x201 | `0x45eb09d` | 1191424 → 1431552 | `components/seg-029-id-201-wlanbt.bin` / SLB2 | `db1e9acc645de990952fb58c23a5a4569aa9c39aa90172640670f6071957e278` |
| 30 / 0x1f | `0x470de9d` | 29920 → 29920 | `tables/seg-030-id-01f-block-table.bin` / opaque/unsupported | `89aa25e6d17187da8f40764da32ae54fb092745584fd178a38415a7f1c00b456` |
| 31 / 0x203 | `0x471537d` | 272123392 → 392167424 | `components/seg-031-id-203-ssd0.system_b` / exFAT | `c3be65d2e56c804b6bf974311925a32d7c5ac43740c7e8ac209c4afa110d4478` |
| 32 / 0x21 | `0x14a9997d` | 111840 → 111840 | `tables/seg-032-id-021-block-table.bin` / opaque/unsupported | `51028679cb9bf7ff6b2fdc2a11614acdaed1514bf63ac82c769782830365ff65` |
| 33 / 0x204 | `0x14ab4e5d` | 972914176 → 1465778176 | `components/seg-033-id-204-ssd0.system_ex_b` / exFAT | `bc5a228ad14388af8084c77cfeb3aba54e3ed7481a9d88a7a68ea95e94060acd` |

Sunt păstrate și watermarkul/tabelele ca intervale brute, fără interpretări de chei. Un singur overlap declarat de 3 bytes există între segmentul comprimat 9 și segmentul 10; ambele intervale brute sunt păstrate. Decodarea zlib se încheie la EOF/checksum, nu interpretează bytes de padding sau ai segmentului următor ca date decomprimate.

Au fost validate **2612 fluxuri zlib** (EOF, checksum și lungime exactă), inclusiv extents cu granularitate de 16 și 512 bytes. Nu a fost apelată nicio operație criptografică de decriptare. Flagurile PUP istorice rămân în descriptori și nu reprezintă singure un test al protecției post-transformare.

## Filesystemuri accesibile

| Imagine | Fișiere directe | Bytes imagine / volum declarat | Clustere alocate | Clustere alocate absente |
| --- | ---: | ---: | ---: | ---: |
| `components/seg-031-id-203-ssd0.system_b` | 671 | 392167424 / 671088640 | 5980 | 0 |
| `components/seg-033-id-204-ssd0.system_ex_b` | 2502 | 1465778176 / 1610612736 | 22360 | 0 |

Ambele volume au sectoare de 4 KiB, clustere de 64 KiB și două FAT-uri. Checksumurile boot principal/backup, bitmapul activ, lanțurile FAT și checksumurile seturilor de intrări sunt verificate. Volumele declară și cozi neprezente în imagine; conform bitmapului, niciun cluster alocat nu lipsește. Nu am adăugat zero-uri și nu am montat sau bootat imaginile. Acest rezultat validează extents disponibile, nu instalarea completă pe discul original PS5.

Au fost desfăcute și cinci ZIP/JAR accesibile, cu CRC verificat și validarea tuturor căilor înainte de scriere. Arhiva public_suffix_list are 1.466 intrări mici; limita inițială de 1.024 a fost corectată la un plafon de 8.192 după verificarea mărimilor și metodei. O eroare într-un copil nu mai oprește analiza fraților independenți.

## Executabile și candidați de boot

Există **645 containere SELF cu headere analizabile**: {'x86-64': 644, 'ARM': 1}. Toate declară segmente criptate. Nu am reconstruit ELF din ele, nu am decomprimat payloadurile lor protejate și nu am folosit interfețe privilegiate. 18 fișiere au bytes suplimentari după dimensiunea SELF declarată: sunt păstrați și raportați, fără atribuirea unei semantici inventate.

| Fișier relevant | Format / ISA | Entry din header | PT_LOAD | Interpretare |
| --- | --- | --- | ---: | --- |
| `components/seg-016-id-005-kernel.bin` | opaque/unsupported / necunoscută | necunoscut | 0 | Payload opac; fără entry sau segmente verificabile |
| `components/seg-008-id-002-updatemode.self` | Sony SELF / x86-64 | `0x400080` | 3 | Metadata SELF; nu bytes executabili în clar |
| `eap/eap_kernel.ebin` | Sony SELF / ARM | `0xc000202c` | 3 | Metadata SELF; nu bytes executabili în clar |
| `sys/SceSysCore.elf` | Sony SELF / x86-64 | `0x80` | 5 | Metadata SELF; nu bytes executabili în clar |
| `vsh/SceShellCore.elf` | Sony SELF / x86-64 | `0x80` | 5 | Metadata SELF; nu bytes executabili în clar |
| `common/lib/libkernel.sprx` | Sony SELF / x86-64 | `0x31e74` | 5 | Metadata SELF; nu bytes executabili în clar |
| `sys/gpudump.elf` | Sony SELF / x86-64 | `0x70` | 5 | Metadata SELF; nu bytes executabili în clar |

`kernel.bin`: 30.769.152 bytes, SHA-256 `d8d505a12a440f43616d0c5251f2d2886d89834b4d6a62c15b3e386ab9b544fd`. Este eticheta segmentului 0x5, nu un ELF verificat. Scanarea integrală nu găsește magic ELF, SELF/PUP sau SLB2. Acest lucru nu stabilește algoritmul protecției și nu dovedește absența oricărui cod posibil în alt format. Nu există un kernel principal în clar demonstrat din el.

`updatemode.self` are un ELF64 x86-64 în header, tip 0xfe00, entry 0x400080 și trei PT_LOAD. Offseturile ELF nu sunt offseturile payloadurilor SELF. `eap/eap_kernel.ebin` are ELF32 ARM, cu trei PT_LOAD și entry 0xc000202c; nu este kernelul amd64 căutat și payloadul rămâne declarat protejat. Extensia .elf a SceSysCore/SceShellCore nu le transformă în ELF în clar.

Sunt prezente firmware Titania în SLB2, containere etichetate secure-loader, biblioteci de sistem, servicii, componente VSH, fonturi și resurse grafice. Nu a fost identificat separat un hypervisor în clar sau un loader cu ABI de boot original documentat. Numele fișierelor grafice/shader și gpudump nu furnizează un contract GPU sau implementarea hardware. Datele în formate nesuportate sunt păstrate integral ca opaque/unsupported; nu sunt declarate automat criptate.

Există și configurație lizibilă: priv/etc/spmem-prx.txt numește biblioteci Agc/AgcDebug și Vdec, cu markeri N/Y a căror semantică nu este inventată; sys/vsh_prefetch_list.dat enumeră biblioteci și servicii pentru ShellCore. Acestea sunt referințe de configurare, nu rezolvarea importurilor, ordinea runtime demonstrată sau contractul de entry kernel.

## Versiune internă

`nested/components__seg-031-id-203-ssd0.system_b/priv/etc/index.dat`: `{"build": "cex", "middleware-build-number": "88959", "middleware-repository-path": "releases/10.60", "release": "0x10600006", "sdk-internal-build-number": "124595", "security-repository-path": "releases/10.60", "sys-repository-path": "releases/10.60", "vsh-build-number": "1613324", "vsh-repository-path": "releases/10.60"}`

`nested/components__seg-033-id-204-ssd0.system_ex_b/etc/index.dat`: `{"build": "cex", "middleware-build-number": "88959", "middleware-repository-path": "releases/10.60", "release": "0x10600006", "sdk-internal-build-number": "124595", "security-repository-path": "releases/10.60", "sys-repository-path": "releases/10.60", "vsh-build-number": "1613324", "vsh-repository-path": "releases/10.60"}`

Cele două index.dat conțin aceleași valori pentru release `0x10600006`, build `cex`, ramurile `releases/10.60`, SDK build `124595` și VSH build `1613324`. version_name.xml furnizează prefixul `25.01`, nu singur versiunea completă. Aceste câmpuri nu substituie autentificarea semnăturilor Sony.
