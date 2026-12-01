"""Build an analysis-only ELF with exact original PT_LOADs and no dynamic loader.

The original metadata is retained in the manifest. No load byte, VA, permission,
memory extent or file offset changes; missing external relocations stay missing.
Never use this representation as a QEMU input.
"""
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64
from ps5lab.globe_entry_probe import KERNEL, EXPECTED
from ps5lab.harness import ROOT, sha256, write_json


def prepare(source=KERNEL, destination=None):
    destination = destination or ROOT/'build/globe-rea/globe700-ptload-analysis.elf'
    if sha256(source) != EXPECTED:
        raise ValueError('Unexpected original kernel')
    contract = inspect_elf64(source)
    loads = [p for p in contract['program_headers'] if p['type'] == 1]
    original = source.read_bytes()
    raw = bytearray(original)
    fields = list(struct.unpack_from('<16sHHIQQQIHHHHHH', raw))
    original_header = dict(zip(('ident','type','machine','version','entry','phoff','shoff','flags',
                               'ehsize','phentsize','phnum','shentsize','shnum','shstrndx'), fields))
    original_header['ident'] = original_header['ident'].hex()
    fields[1] = 2  # Analysis-only ET_EXEC: no loader relocation or invented slide.
    fields[5] = 64
    fields[6] = 0
    fields[9:14] = [56, len(loads), 0, 0, 0]
    struct.pack_into('<16sHHIQQQIHHHHHH', raw, 0, *fields)
    for index, segment in enumerate(loads):
        struct.pack_into('<II6Q', raw, 64+index*56, *(segment[k] for k in
                         ('type','flags','offset','vaddr','paddr','filesz','memsz','align')))
    assert 64+len(loads)*56 <= min(p['offset'] for p in loads)
    for p in loads:
        assert raw[p['offset']:p['offset']+p['filesz']] == original[p['offset']:p['offset']+p['filesz']]
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(raw)
    derived = inspect_elf64(destination)
    for a, b in zip(loads, derived['program_headers']):
        assert all(a[k] == b[k] for k in ('type','flags','offset','vaddr','paddr','filesz','memsz','align','sha256'))
    report = dict(schema='globe700-verified-analysis-representation-v1',
                  original_sha256=EXPECTED, derived_sha256=sha256(destination),
                  original_header=original_header, original_program_headers=contract['program_headers'],
                  loads=loads, exact_file_backed_bytes=sum(p['filesz'] for p in loads),
                  all_load_bytes_identical=True, all_load_coordinates_preserved=True,
                  metadata_changes=['ET_EXEC', 'PT_LOAD-only header table at offset 64',
                                    'no section table', 'no PT_DYNAMIC import/relocations'],
                  original_relocations_applied=False, symbols_invented=False,
                  executable_in_lab=False, missing_external_suffix_included=False,
                  original_unchanged=sha256(source) == EXPECTED)
    write_json(ROOT/'evidence/globe700-rea/representation.json', report)
    print(json.dumps(dict(path=str(destination), sha256=report['derived_sha256'],
                          preserved_load_bytes=report['exact_file_backed_bytes'])))


if __name__ == '__main__':
    prepare()
