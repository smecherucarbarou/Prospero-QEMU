"""Fetch only public text references, or reverify the cached source hashes."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import sys
import urllib.request

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

CACHE=ROOT/'research/globe700-cpu-contract-public'
OUT=ROOT/'evidence/globe700-cpu-contract'
SOURCES={
    'linux-msr-index.h':'https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/include/asm/msr-index.h',
    'linux-brs.c':'https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/events/amd/brs.c',
    'linux-lbr.c':'https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/events/amd/lbr.c',
    'linux-cpufeatures.h':'https://raw.githubusercontent.com/torvalds/linux/v6.10/arch/x86/include/asm/cpufeatures.h',
    'freebsd-initcpu.c':'https://raw.githubusercontent.com/freebsd/freebsd-src/releng/11.0/sys/amd64/amd64/initcpu.c',
    'freebsd-identcpu.c':'https://raw.githubusercontent.com/freebsd/freebsd-src/releng/11.0/sys/x86/x86/identcpu.c',
    'freebsd-frame.h':'https://raw.githubusercontent.com/freebsd/freebsd-src/releng/11.0/sys/x86/include/frame.h',
    'freebsd-specialreg.h':'https://raw.githubusercontent.com/freebsd/freebsd-src/releng/11.0/sys/x86/include/specialreg.h',
    'ps5-linux-linux.patch':'https://raw.githubusercontent.com/ps5-linux/ps5-linux-patches/14728289cc8a06a1d5ba40be82879695a88b00fc/linux.patch',
}
TERMS=('c000010f','c0000110','c0000111','c0000112','c0000113','c0000114','c0000115','c0000116','c0000117',
       'DBG_EXTN_CFG','LBRV2EN','LBR_EXT','BRS','TF_HAS','CPUID2_HV')


def collect(item,fetch):
    name,url=item;path=CACHE/name
    if fetch and not path.exists():
        request=urllib.request.Request(url,headers={'User-Agent':'PS5Lab-public-reference-audit'})
        try:
            with urllib.request.urlopen(request,timeout=25) as r:
                data=r.read((4<<20)+1)
            if len(data)>4<<20:
                raise ValueError('Public text reference exceeds size limit')
            data.decode('utf-8') # Text only. Never execute a fetched file.
            path.write_bytes(data)
        except Exception as e:
            return dict(name=name,url=url,status='unavailable',error=str(e))
    if not path.exists():
        return dict(name=name,url=url,status='not-cached')
    text=path.read_text(encoding='utf-8')
    normalized=text.lower().replace('_','')
    matches={term:[n for n,line in enumerate(text.splitlines(),1) if term.lower() in line.lower()]
             for term in TERMS if not term.startswith('c000')}
    return dict(name=name,url=url,status='cached-and-hash-verified',path=str(path),
        bytes=path.stat().st_size,sha256=sha256(path),term_line_numbers=matches,
        private_indices_present=[term for term in TERMS if term.startswith('c000') and term in normalized])


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fetch',action='store_true');args=parser.parse_args()
    CACHE.mkdir(parents=True,exist_ok=True);OUT.mkdir(parents=True,exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        records=list(pool.map(lambda item:collect(item,args.fetch),SOURCES.items()))
    previous=OUT/'public-sources.json'
    if previous.exists():
        expected={r.get('name'):r.get('sha256') for r in json.loads(previous.read_text())['sources']}
        for record in records:
            if expected.get(record['name']) and record.get('sha256'):
                assert record['sha256']==expected[record['name']],record['name']+' cached content changed'
    # Pin upstream objects without altering the patched source tree.
    commit='98b060da3a4f92b2a994ead5b16a87e783baf77c'
    for name in ('cpu.c','cpu.h','tcg/system/misc_helper.c'):
        source=f'target/i386/{name}'
        raw=subprocess.check_output(['git','-C',str(ROOT/'third_party/qemu'),'show',f'{commit}:{source}'])
        path=CACHE/('qemu-'+name.replace('/','-'));path.write_bytes(raw)
        records.append(dict(name=path.name,url=f'https://github.com/qemu/qemu/blob/{commit}/{source}',
            status='pinned-git-object',commit=commit,path=str(path),sha256=sha256(path),bytes=len(raw),
            private_indices_present=[term for term in TERMS if term.startswith('c000') and term in raw.decode().lower().replace('_','')]))
    manuals=json.loads((ROOT/'evidence/globe700-lbr/public-sources.json').read_text())
    for item in manuals['primary_documents']:
        assert sha256(item['path'])==item['sha256']
        records.append(dict(**item,status='existing-manufacturer-document-hash-reverified'))
    write_json(OUT/'public-sources.json',dict(sources=records,
        amd_osrr=manuals['osrr'],
        sony_retail_specification=dict(url='https://blog.playstation.com/2020/03/18/unveiling-new-details-of-playstation-5-hardware-technical-specs/',
            finding='Retail PS5 documented as custom x86-64 AMD Ryzen Zen2, 8 cores / 16 threads; not a CPUID capture of this devkit'),
        evidence_classes=dict(A='public AMD architecture and open source implementations',
            B='original Sony opcode/data-flow evidence in private-contract.json',
            C='explicit hypotheses in hypotheses.json',D='unknown hardware semantics; no implementation'),
        warning='No matching definition in these files is not proof that hardware lacks a register. No private source or hardware capture was obtained.'))
    print(json.dumps([(r.get('name',r.get('path')),r['status']) for r in records]))


if __name__=='__main__':main()
