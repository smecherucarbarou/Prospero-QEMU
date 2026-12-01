"""Reproducible original-byte disassembly; never starts the Sony guest."""
import json
import csv
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.elf_contract import inspect_elf64, file_offset
from ps5lab.globe_entry_probe import KERNEL, EXPECTED
from ps5lab.harness import ROOT, sha256, write_json, tool
from ps5lab.msr_inventory import Flow

OUT = ROOT / 'evidence/globe700-efi-vm'
WINDOWS = {
    'adapter': (0xffffffff80bc73d0, 0xffffffff80bc74df),
    'efi-converter': (0xffffffff80bcde40, 0xffffffff80bce130),
    'interval-insert': (0xffffffff80bc88e0, 0xffffffff80bc89e5),
    'interval-carve': (0xffffffff80bc89f0, 0xffffffff80bc8b23),
    'map-adjust': (0xffffffff80bce130, 0xffffffff80bce540),
    'map-reservations': (0xffffffff80bce540, 0xffffffff80bcf610),
    'pmap-bootstrap': (0xffffffff80aa3480, 0xffffffff80aa4980),
    'vm-physical-builder': (0xffffffff80bc9dd0, 0xffffffff80bcac70),
    'sysinit-956': (0xffffffff809c9000, 0xffffffff809c91c0),
    'sysinit-1441': (0xffffffff80d39ff0, 0xffffffff80d3a170),
    'sysinit-245': (0xffffffff8062f730, 0xffffffff8062f8b0),
    'sysinit-1244': (0xffffffff80bcf610, 0xffffffff80bcf790),
    'metadata-callee': (0xffffffff80dc22c0, 0xffffffff80dc2540),
    'vm-page-startup-candidate': (0xffffffff80d34040, 0xffffffff80d34b80),
    'vm-page-constants': (0xffffffff80d33ff0, 0xffffffff80d34040),
    'memory-callback-thunk': (0xffffffff804b6f60, 0xffffffff804b6f68),
}


def main():
    assert sha256(KERNEL) == EXPECTED
    OUT.mkdir(parents=True, exist_ok=True)
    build = ROOT / 'build/globe-efi-vm'
    build.mkdir(parents=True, exist_ok=True)
    contract = inspect_elf64(KERNEL)
    loads = [s for s in contract['program_headers'] if s['type'] == 1]
    data = KERNEL.read_bytes()
    flow = Flow(data, loads)
    references = []; windows = []
    for name, (start, end) in WINDOWS.items():
        at = start
        lines = []; decoded = {}
        while at < end:
            i = flow.instruction(at)
            if at+i.size > end:
                break
            decoded[at] = i.bytes.hex()
            lines.append(f'{at:016x}: {i.bytes.hex():24} {i.mnemonic} {i.op_str}')
            for op in i.operands:
                if op.type == 3 and i.reg_name(op.mem.base) == 'rip':
                    references.append(dict(window=name, rip=at, instruction=f'{i.mnemonic} {i.op_str}',
                                           target=at+i.size+op.mem.disp))
            at += i.size
        (OUT / f'{name}.txt').write_text('\n'.join(lines)+'\n')
        raw = data[file_offset(loads, start, at-start):file_offset(loads, start, at-start)+at-start]
        binary = build / f'{name}.bin'
        binary.write_bytes(raw)
        result = subprocess.run([tool('objdump', []), '-D', '-w',
            '-b', 'binary', '-m', 'i386:x86-64', '-M', 'intel', f'--adjust-vma={start}', str(binary)],
            check=True, capture_output=True, text=True, timeout=30)
        (OUT / f'{name}-objdump.txt').write_text(result.stdout)
        other = {}
        for line in result.stdout.splitlines():
            match = re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s)+)',line)
            if match:
                other[int(match[1],16)] = ''.join(match[2].split())
        assert decoded == other, name+' decoder instruction-boundary disagreement'
        windows.append(dict(name=name,start=start,end=at,sha256=sha256(binary),
                            instructions=len(decoded),objdump_capstone_bytes_and_boundaries_agree=True,
                            scope='Original-byte window; may include adjacent functions and padding'))
    write_json(OUT / 'rip-references.json', references)
    write_json(OUT / 'disassembly-windows.json', windows)
    def target(at):
        i=flow.instruction(at)
        assert i.mnemonic in ('call','jmp') and i.operands[0].type==2
        return i.operands[0].imm & ((1<<64)-1)
    calls=[(0xffffffff804b6f60,0xffffffff80bc73d0),
           (0xffffffff80bc741e,0xffffffff80bcde40),
           (0xffffffff80bc7489,0xffffffff80bc88e0),
           (0xffffffff80bcded3,0xffffffff80bc88e0),
           (0xffffffff80bca004,0xffffffff80bce130),
           (0xffffffff80bca010,0xffffffff80aa3480),
           (0xffffffff80bca0bf,0xffffffff80bce540),
           (0xffffffff80bcaadf,0xffffffff80dc22c0),
           (0xffffffff809c9006,0xffffffff80d33ff0),
           (0xffffffff809c9012,0xffffffff80d34040),
           (0xffffffff80d346ac,0xffffffff80814220)]
    for at,to in calls:assert target(at)==to,(hex(at),hex(to))
    sysinit=list(csv.DictReader((ROOT/'evidence/globe700-boot-prerequisites/sysinit.csv').open()))
    vm_entries=[r for r in sysinit if int(r['ordinal']) in (245,956,1244,1441)]
    globals_by_rip={r['rip']:r['target'] for r in references}
    descriptions={
        0xffffffff80bcdfc7:'ACPI auxiliary base/byte-length pairs, maximum nine without panic',
        0xffffffff80bc9f56:'upper physical PFN, shift14 (can later be overridden/clamped)',
        0xffffffff80bca117:'sum of first physical map byte lengths plus platform accounting',
        0xffffffff80bca160:'sum of second physical map byte lengths',
        0xffffffff80bca200:'physical interval array copied from local builder map',
        0xffffffff80bca23b:'physical interval last-start index',
        0xffffffff80bca50d:'second 16K page enumeration array (dump/reservation role inferred)',
        0xffffffff80bca514:'phys_avail-like zero-terminated base/end array',
        0xffffffff80bca74c:'counter incremented for accepted 16K physical pages',
        0xffffffff80d34003:'default VM page size scalar 0x4000',
        0xffffffff80d3460d:'page-record array virtual base from mapping call',
    }
    contract=dict(schema='globe700-native-efi-vm-static-v1',kernel_sha256=EXPECTED,
        direct_transfers=[dict(rip=at,target=to,bytes=flow.instruction(at).bytes.hex()) for at,to in calls],
        calling_convention='Observed SysV AMD64 register usage; names below are analytical, not recovered symbols',
        adapter=dict(entry=0xffffffff80bc73d0,RDI='native preload module handle',RSI='qword base/end interval buffer',
            RDX='pointer to signed 32-bit insertion index',efi_tag=0x9004,smap_tag=0x9001,
            choice='EFI wins when both metadata tags exist; otherwise 20-byte SMAP records with type==1',
            no_map='neither tag: fatal diagnostic/UD2 path',smap_length='uint32 immediately before payload',
            smap_fields={'base':0,'length_bytes':8,'type_uint32':16},smap_stride=20),
        efi=dict(entry=0xffffffff80bcde40,header_bytes=32,header_fields={'map_bytes_u64':0,'descriptor_stride_u64':8},
            descriptor_fields={'type_u32':0,'physical_u64':8,'virtual_u64_not_used_here':16,'pages_4k_u64':24,'attributes_diagnostic_u64':32},
            header_version='not checked by native routine; laboratory verifier requires version1',
            count='u64 unsigned division map_bytes/stride, then signed low32 count; no native remainder validation',
            usable_types=list((1,2,3,4,7)),usable_mask=0x9e,auxiliary_types=[9,10],auxiliary_mask=0x600,
            ignored_types='all remaining types; attributes do not gate acceptance in this routine',
            bytes_conversion='pages SHL12, unchecked 64-bit truncation',
            auxiliary='base and byte LENGTH, not end; 10th write followed by fatal path'),
        insertion=dict(entry=0xffffffff80bc88e0,RDI='base',RSI='byte length',RDX='qword array',RCX='int32 index pointer',
            initial_state='caller zeroes 30 qwords and index=0; next-empty pair is sentinel',
            representation='half-open [base,base+length) pairs; index is next-empty start until caller subtracts2',
            capacity=14,capacity_note='15th separate insertion sets index30 and returns0 before writing pair',
            empty_length='returns1 without insertion',overlap='returns1, interval ignored; optional diagnostic',
            adjacency='prepend checked before extending left; a bridge need not coalesce both neighbors',
            overflow='base+length unchecked; verifier forbids any unrepresentable end'),
        rounding=dict(efi_shift=12,vm_shift=14,vm_page_bytes=16384,
            starts=dict(rip=0xffffffff80bca588,formula='ceil(start/16384)*16384'),
            ends=dict(rip=0xffffffff80bca568,formula='floor(end/16384)*16384, capped by max-PFN<<14'),
            advance_rip=0xffffffff80bca7a5,advance_bytes=0x4000,
            kernel_exclusion=dict(start_compare_rip=0xffffffff80bca5c7,end_compare_rip=0xffffffff80bca5cc,
                rule='skip page whose aligned start is in [computed kernel physical start, post-pmap free-end)'),
            qualification='a full firmware/reserved hole stays excluded; rounded-in RAM is not automatically allocatable'),
        globals=[dict(rip=rip,address=globals_by_rip[rip],meaning=meaning) for rip,meaning in descriptions.items()],
        sysinit_entries=vm_entries,
        metadata=dict(callee=0xffffffff80d34040,symbol='vm_page_startup candidate from operations and public comparison',
            input='rounded-up virtual free address; zero-terminated physical arrays at 844807F0 and 844808F0',
            bitmap_rips=[0xffffffff80d34486,0xffffffff80d34497],
            bitmap_formula='roundup(ceil((dump_avail_max_end>>14)/8),16384); native intermediate EAX is 32bit',
            bitmap_physical_array=0xffffffff844809f0,
            record_count_rip=0xffffffff80d3458d,record_stride_rip=0xffffffff80d345a5,record_stride=120,
            array_base=0xffffffff8462e140,record_field=dict(offset=0x68,initial_value=0xb,rip=0xffffffff80d34706),
            physical_segment_registration_candidate=0xffffffff80814220,
            additional_costs='boot-page pool, message buffer, platform metadata and page tables; total depends on not-yet-executed branches'),
        unresolved=[dict(rip=0xffffffff80bce39e,contract='conditional carve size16GiB minus offset0 or2GiB; neither fits this512MiB guest'),
            dict(rip=0xffffffff80bceca4,contract='platform descriptor indexing stride96; global fields must remain mutually consistent'),
            dict(rip=0xffffffff80dc22c9,contract='VMMCALL with EAX=0x1f; host/platform ABI unknown, no stub success allowed'),
            dict(rip=0xffffffff80aa44ac,contract='native CR3 replacement; laboratory map is not native final direct-map state')],
        sony_execution=False,full_512m_native_vm_consumption_proven=False)
    write_json(OUT/'native-contract.json',contract)
    (OUT/'dependencies.mmd').write_text('''flowchart TD
  cpu["Known CPU fault before 80BC9DD0"] --> builder["80BC9DD0 physical builder: not executed"]
  builder --> thunk["82E58200 -> 804B6F60 -> 80BC73D0"]
  thunk --> efi["tag9004: 80BCDE40 / 4K EFI pages"]
  thunk --> smap["fallback tag9001: 20-byte SMAP/type1"]
  efi --> insert["80BC88E0: 14 bounded half-open intervals"]
  smap --> insert
  insert --> platform["80BCE130: platform queries and conditional14/16GiB carve"]
  platform --> pmap["80AA3480: updates free-end; CR3 at80AA44AC"]
  pmap --> reserve["80BCE540: 96-byte platform descriptors / reservations"]
  reserve --> pages["80BCA568/588: inward16K rounding; kernel exclusion"]
  pages --> avail["844807F0 phys_avail-like array; 844809F0 second array"]
  avail --> hypercall["80BCAADF -> 80DC22C0: VMMCALL EAX1F"]
  hypercall --> ret["80BC9030 must return before SYSINIT"]
  ret --> si["SYSINIT ordinal956 / 809C9000 / subsystem01000000 order0"]
  si --> startup["80D34040: arrays844807F0 and844808F0"]
  startup --> metadata["bitmap roundup16K; page records stride120; base8462E140"]
  metadata --> allocator["80814220 physical segment registration candidate"]
  allocator --> later["VM/KMEM, page daemon, rootfs, init; not executed"]
''')
    print(json.dumps(dict(windows=len(WINDOWS), rip_references=len(references), sony_execution=False)))


if __name__ == '__main__':
    main()
