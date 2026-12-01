# Globe 7.00: NAND și pregătirea dispatch-ului SYSINIT

Progresul concret este un planificator SYSINIT care aplică filtrul original
**înainte** de sortarea nativă. Producătorul pre-entry MPBS rămâne necunoscut;
niciun rezultat de mai jos nu reprezintă o nouă inițializare Sony executată.

1. **Git.** Plecare `4c8e69177ef8359832add8292afc9fd171f50c30`, branch
   `experimental/phase3-boot`. `main` și istoricul sunt păstrate. Cele șase
   JSON-uri brute anterioare sunt conservate; noile JSON-uri mari sunt arhivate
   gzip lossless. Commit local, fără push; hash-ul rezultat este în răspunsul final.
2. **Candidați pre-entry.** Șase poziții prioritizate din inventarul existent:
   secure-loader C/D 10.60, NAND0 Globe, EAP KBL, payload kernel și NAND1 cu
   analiza radio anterioară reutilizată. Identitățile candidaților citiți au fost
   verificate. Nu s-au repetat inventarul larg sau scanarea celor 654 ELF-uri.
   Noutate: NAND0 conține la **offset `0x800`** un envelope din familia structurală
   secure-loader, cu header `0x400`, payload `0x63960`, end `0x64560`.
   Bytes diferă de componentele 10.60 inspectate. Nu sunt demonstrate versiunea
   payload-ului, arhitectura, protecția, semnătura sau rolul său înainte de entry.
   Nu s-a dezasamblat arbitrar payload opac și nu s-a încercat decriptarea.
3. **Handoff original.** Neidentificat. Contractul JSON separă bytes și instrucțiuni
   originale, inferențe, intrarea sintetică măsurată și necunoscute. Păstrează ABI-ul
   de stack cunoscut: DWORD la +4/+8, PFN în unități de 4 KiB; registrele RDI/RSI
   la intrare nu sunt acele argumente. Valorile originale exacte ale CPU/GDT/IDT,
   placement-ului și contextului firmware rămân necunoscute.
4. **MPBS.** Backing-ul inițial, bytes, ownership-ul și producătorul nu au fost
   recuperate. Envelope-ul NAND nu furnizează o legătură către MPBS.
5. **CR3 și mapping.** Root-ul runtime anterior `0x18351000` rămâne separat de
   rădăcina originală de intrare necunoscută. Nu a fost reluat ca handoff.
6. **Comparație entry.** Modelul A măsurat satisface șase precondiții și ratează
   citirea MPBS. Modelul C al artefactelor pre-entry nu stabilește cele șapte
   precondiții. Pentru ambele, 23 de valori CPU originale exacte sunt necunoscute.
   Biții lipsă nu sunt transformați în zero; sursele conflictuale nu primesc un
   câștigător arbitrar. Nu a fost demonstrat un nou bug de argument/registre.
7. **Probe diferențiale.** Cinci experimente offline verifică descriptor complet,
   adresă înainte de interval, ultimul descriptor complet, depășirea limitei cu
   un byte și selector invalid. Modelul este comparat cu un interpret separat al
   instrucțiunilor originale. Selectorul invalid este un control sintetic care
   contrazice valoarea originală RO=3; nu este o stare Sony admisibilă. Nicio
   structură MPBS inventată, nicio injecție guest, zero instrucțiuni Sony native
   adăugate. Repetarea aliasului MPBS deja respins nu ar fi adus dovezi noi.
8. **Îmbunătățire implementată.** Callsite `FFFFFFFF8074C0DE` transmite EDI=16,
   EDX=40 către `FFFFFFFF80CC30F0`. Selectorul original RO la `FFFFFFFF8185B308`
   este 3. Au fost extrase jump table-ul și cele cinci ramuri de intervale,
   cu RIP-uri, bytes și bounds. Capstone/objdump și REA/Ghidra se coroborează.
   Limitele funcției din proiectul privat sunt limite explicite de analiză,
   nu simboluri originale autentificate. Filtrul admite **1.261/1.611** descriptori,
   dintre care **1.260 activi**. Eliminarea celor 350 înaintea sortării instabile
   schimbă **1.108 poziții active** față de vechea ordine nefiltrată. Oracle-ul
   pe bytes originali confirmă toate cele 1.611 decizii. Snapshot-ul RW de la
   frontieră are aceleași bounds și același plan activ; acestea sunt totuși globale
   **writable**, deci se recapturează înainte de dispatch. Înregistrarea dinamică
   a unui set nou impune refiltrare/resortare. Cursorii current/pending sunt în BSS,
   fără snapshot în fișier; trebuie verificată și lista efectiv selectată înainte
   de folosirea planului pentru array-ul implicit. Niciun callback nu este marcat
   executat. Sunt exportate ordinea, argumentele, marker-ul de completare de după
   return și graful condițional către create_init/cerințele userspace.
9. **Frontieră.** Neschimbată; nu există o corecție de loader/QEMU justificată.
   Nicio nouă încercare Sony, niciun patch de instrucțiuni sau mapping guest.
10. **Numărători.** Experimental: 17.280, cu 68 evenimente REP parțiale excluse.
    Strict: 15.806 + 18 + 18 = 15.842. Oracle-ul este simulare pe host, nu
    retirement nativ; nu se adună la niciuna dintre configurații.
11. **Main.** Nu a revenit; nicio rutină Sony nouă finalizată.
12. **Userspace Sony.** Niciun proces autentic pornit. Planificarea create_init
    nu dovedește crearea sau execuția primului proces.
13. **Blocaje.** Producătorul/bytes/ownership-ul MPBS și CR3/tabelele timpurii;
    apoi pmap/main și dispatch SYSINIT real. Sufixul cu 14.970 destinații de
    relocare rămâne fără ownership rezolvat și nemapat. Pentru planul SYSINIT se
    cer bounds și setul de descriptori recapturate înainte de dispatch.
14. **Validare.** 359/359 teste Python, dintre care 31 noi; regresii MSR strict și
    opt-in trecute. Oracle independent 1.611/1.611 și cinci probe diferențiale
    concordante. REA/Ghidra nu au fost reinstalate; numai copia privată
    `entry-research-projects` a fost extinsă. Reprezentarea ELF existentă și
    proiectele anterioare sunt păstrate. Manifestul înregistrează conservarea
    artefactelor și rezultatele; limitarea probei paging istorice RSVD #PF 9/8
    rămâne documentată în raportul anterior, fără o „corecție” speculativă.

Cod nou: `ps5lab/boot_envelope.py`, `entry_evidence.py`, `sysinit_plan.py`,
`sysinit_oracle.py`; trei scripturi de analiză și teste adverse independente.
Evidențe în `evidence/globe700-entry-research/`: `boot-candidates.json`,
`entry-contract.json`, `entry-comparison.md/json`, `sysinit-filter.json`,
`sysinit-plan.md/json.gz`, `sysinit-oracle.json.gz`, `differential-experiments.json`,
`sysinit-readiness-graph.json/mmd`, `preservation.json`, `manifest.json`.

Reproducere offline, folosind mediul existent:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/investigate-boot-candidates.py
python scripts/build-sysinit-plan.py
python scripts/compare-entry-state.py
$env:PS5LAB_QEMU='build/globe-sony-msr\qemu-system-x86_64.exe'
python -m unittest discover -s tests -v
python scripts/record-entry-research.py
```

Comparatorul acceptă și `--requirements FILE --models FILE --output DIRECTORY`.
Bazele Ghidra, firmware-ul, NAND-ul și kernelul nu sunt duplicate în Git.
