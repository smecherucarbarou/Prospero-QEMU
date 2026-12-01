"""Render the component and boot-feasibility reports from observed metadata."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json


def main():
    report=json.loads((ROOT/'evidence/phase15/firmware-components.json').read_text(encoding='utf-8'))
    components=report['components'];docs=ROOT/'docs';selfs=[r for r in components if r['analysis']['format']=='Sony SELF']
    rows=['# Faza 15 — componentele firmware 10.60','',
        f"Inventar: **{len(components):,} fișiere**, **{report['extracted_bytes']:,} octeți** materializați separat în "
        '`research/firmware-1060` (local, not distributed). Totalul include containerele, fluxurile stocate și fișierele '
        'din ele; nu reprezintă bytes unici sau un kernel mai complet. Originalul rămâne neschimbat.','',
        '[firmware-components.json](../evidence/phase15/firmware-components.json) păstrează pentru fiecare '
        'fișier calea relativă, părintele, offsetul sau lista de extents, transformarea, dimensiunea, '
        'SHA-256, formatul, starea verificabilă a protecției/comprimării și metadata executabilă disponibilă. '
        'Nu include conținutul fișierelor. Toate binarele extrase rămân ignorate de Git.','',
        '## Segmentele PUP','',
        'Tabelul PUP are 34 descriptoruri de 32 bytes la offset 0x20. Partea header are 1.488 bytes, '
        'partea hash 3.648; primul segment începe la 0x1410. ID-urile și numele sunt etichetele '
        'uneltei publice fixate în sources.json, nu autentificarea conținutului. Indicii disting '
        'tabelele de date cu același ID.','',
        '| Index / ID | Offset original | Bytes stocați → extrași | Componentă / format | SHA-256 extras |',
        '| --- | --- | ---: | --- | --- |']
    for s in report['pup']['segments']:
        record=next(r for r in components if r.get('segment_index')==s['index'] and not r['path'].startswith('stored/'))
        rows.append(f"| {s['index']} / {s['id']:#x} | `{s['offset']:#x}` | {s['stored_bytes']} → {record['bytes']} | `{record['path']}` / {record['analysis']['format']} | `{record['sha256']}` |")
    rows+=['',
        'Sunt păstrate și watermarkul/tabelele ca intervale brute, fără interpretări de chei. '
        'Un singur overlap declarat de 3 bytes există între segmentul comprimat 9 și segmentul 10; '
        'ambele intervale brute sunt păstrate. Decodarea zlib se încheie la EOF/checksum, '
        'nu interpretează bytes de padding sau ai segmentului următor ca date decomprimate.','',
        f"Au fost validate **{sum(len(r.get('compression_blocks',[])) for r in components)} fluxuri zlib** "
        '(EOF, checksum și lungime exactă), inclusiv extents cu granularitate de 16 și 512 bytes. '
        'Nu a fost apelată nicio operație criptografică de decriptare. Flagurile PUP istorice '
        'rămân în descriptori și nu reprezintă singure un test al protecției post-transformare.','',
        '## Filesystemuri accesibile','',
        '| Imagine | Fișiere directe | Bytes imagine / volum declarat | Clustere alocate | Clustere alocate absente |',
        '| --- | ---: | ---: | ---: | ---: |']
    for r in components:
        if fs:=r['analysis'].get('exfat'):
            rows.append(f"| `{r['path']}` | {fs['files']} | {fs['present_image_bytes']} / {fs['declared_volume_bytes']} | {fs['allocated_clusters']} | {len(fs['allocated_clusters_outside_image'])} |")
    rows+=['',
        'Ambele volume au sectoare de 4 KiB, clustere de 64 KiB și două FAT-uri. '
        'Checksumurile boot principal/backup, bitmapul activ, lanțurile FAT și checksumurile '
        'seturilor de intrări sunt verificate. Volumele declară și cozi neprezente în imagine; '
        'conform bitmapului, niciun cluster alocat nu lipsește. Nu am adăugat zero-uri și nu '
        'am montat sau bootat imaginile. Acest rezultat validează extents disponibile, '
        'nu instalarea completă pe discul original PS5.','',
        'Au fost desfăcute și cinci ZIP/JAR accesibile, cu CRC verificat și validarea tuturor '
        'căilor înainte de scriere. Arhiva public_suffix_list are 1.466 intrări mici; '
        'limita inițială de 1.024 a fost corectată la un plafon de 8.192 după verificarea '
        'mărimilor și metodei. O eroare într-un copil nu mai oprește analiza fraților independenți.','',
        '## Executabile și candidați de boot','',
        f"Există **{len(selfs)} containere SELF cu headere analizabile**: "
        f"{dict(Counter(r['analysis']['architecture'] for r in selfs))}. "
        'Toate declară segmente criptate. Nu am reconstruit ELF din ele, nu am decomprimat '
        'payloadurile lor protejate și nu am folosit interfețe privilegiate. '
        '18 fișiere au bytes suplimentari după dimensiunea SELF declarată: sunt păstrați '
        'și raportați, fără atribuirea unei semantici inventate.','',
        '| Fișier relevant | Format / ISA | Entry din header | PT_LOAD | Interpretare |',
        '| --- | --- | --- | ---: | --- |']
    names=('kernel.bin','updatemode.self','eap_kernel.ebin','SceSysCore.elf','SceShellCore.elf','libkernel.sprx','gpudump.elf')
    selected=[]
    for name in names:
        r=next(r for r in components if r['path'].endswith(name));a=r['analysis'];selected.append(r)
        entry=f"`{a['entry']:#x}`" if a['entry'] is not None else 'necunoscut'
        rows.append(f"| `{r.get('filesystem_path',r['path'])}` | {a['format']} / {a['architecture'] or 'necunoscută'} | {entry} | {len(a['loadable_segments'])} | "+
            ('Payload opac; fără entry sau segmente verificabile' if name=='kernel.bin' else 'Metadata SELF; nu bytes executabili în clar')+' |')
    rows+=['',
        '`kernel.bin`: 30.769.152 bytes, SHA-256 '
        '`d8d505a12a440f43616d0c5251f2d2886d89834b4d6a62c15b3e386ab9b544fd`. '
        'Este eticheta segmentului 0x5, nu un ELF verificat. Scanarea integrală nu găsește '
        'magic ELF, SELF/PUP sau SLB2. Acest lucru nu stabilește algoritmul protecției și '
        'nu dovedește absența oricărui cod posibil în alt format. Nu există un kernel '
        'principal în clar demonstrat din el.','',
        '`updatemode.self` are un ELF64 x86-64 în header, tip 0xfe00, entry 0x400080 și '
        'trei PT_LOAD. Offseturile ELF nu sunt offseturile payloadurilor SELF. '
        '`eap/eap_kernel.ebin` are ELF32 ARM, cu trei PT_LOAD și entry 0xc000202c; '
        'nu este kernelul amd64 căutat și payloadul rămâne declarat protejat. '
        'Extensia .elf a SceSysCore/SceShellCore nu le transformă în ELF în clar.','',
        'Sunt prezente firmware Titania în SLB2, containere etichetate secure-loader, '
        'biblioteci de sistem, servicii, componente VSH, fonturi și resurse grafice. '
        'Nu a fost identificat separat un hypervisor în clar sau un loader cu ABI de boot '
        'original documentat. Numele fișierelor grafice/shader și gpudump nu furnizează '
        'un contract GPU sau implementarea hardware. Datele în formate nesuportate sunt '
        'păstrate integral ca opaque/unsupported; nu sunt declarate automat criptate.','',
        'Există și configurație lizibilă: priv/etc/spmem-prx.txt numește biblioteci Agc/AgcDebug '
        'și Vdec, cu markeri N/Y a căror semantică nu este inventată; sys/vsh_prefetch_list.dat '
        'enumeră biblioteci și servicii pentru ShellCore. Acestea sunt referințe de configurare, '
        'nu rezolvarea importurilor, ordinea runtime demonstrată sau contractul de entry kernel.','',
        '## Versiune internă','']
    for r in report['internal_version_metadata']:
        rows.append(f"`{r['path']}`: `{json.dumps(r['fields'],sort_keys=True)}`")
        rows.append('')
    rows+=['Cele două index.dat conțin aceleași valori pentru release '
        '`0x10600006`, build `cex`, ramurile `releases/10.60`, SDK build `124595` și '
        'VSH build `1613324`. version_name.xml furnizează prefixul `25.01`, nu singur '
        'versiunea completă. Aceste câmpuri nu substituie autentificarea semnăturilor Sony.']
    (docs/'PHASE15_1060_COMPONENTS.md').write_text('\n'.join(rows)+'\n',encoding='utf-8',newline='\n')
    text_evidence=[]
    for wanted in ('priv/etc/spmem-prx.txt','sys/vsh_prefetch_list.dat'):
        record=next(r for r in components if r.get('filesystem_path')==wanted)
        path=ROOT/'research/firmware-1060'/record['path']
        if path.stat().st_size>65536:raise ValueError('Unexpected configuration size')
        data=path.read_bytes()
        if hashlib.sha256(data).hexdigest()!=record['sha256']:raise ValueError('Configuration artifact changed')
        lines=[line.strip() for line in data.decode('ascii').splitlines() if line.strip() and not line.startswith('#')]
        text_evidence.append(dict(path=record['path'],sha256=record['sha256'],bytes=record['bytes'],
            entries=lines,entry_count=len(lines),meaning='Static configuration references; not a verified CPU/loader ABI or proof dependencies execute'))
    write_json(ROOT/'evidence/phase15/dependency-evidence.json',dict(text_configuration=text_evidence,
        original_loader_register_contract_found=False,protected_dynamic_imports_reconstructed=False))
    write_json(ROOT/'evidence/phase15/boot-feasibility.json',dict(decision='NO_GO',
        plaintext_host_kernel_identified=report['plaintext_kernel_found'],standalone_plaintext_elfs=report['standalone_plaintext_elfs'],
        protected_self_headers=len(selfs),self_architectures=dict(Counter(r['analysis']['architecture'] for r in selfs)),
        selected_components=[{k:v for k,v in r.items() if k in ('path','bytes','sha256','analysis')} for r in selected],
        original_loader_contract_available=False,original_cpu_state_available=False,original_memory_map_available=False,
        coherent_runtime_checkpoint_available=False,sony_1060_instructions_executed=0,
        current_qemu_architectural_defect_demonstrated=False,security_bypasses_added=False,
        prior_sony_milestone=dict(firmware='13.60',instructions=105,first_fault='GP(0) at ffffffff9ea9263d',new_execution_in_phase15=False),
        findings_better_for_static_analysis=True,findings_sufficient_for_authentic_boot=False,
        missing_prerequisites=report['boot_blockers']))
    print(json.dumps(dict(component_report=True,boot_feasibility_evidence=True,files=len(components),decision='NO_GO')))


if __name__=='__main__':main()
