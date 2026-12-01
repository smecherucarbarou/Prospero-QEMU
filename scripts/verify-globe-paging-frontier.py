"""Reproduce the saved Globe 7.00 paging stop from raw QEMU evidence."""

import argparse
import gzip
import json
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from ps5lab.early_paging import canonical
from ps5lab.efi_guest_map import parse_e820
from ps5lab.elf_contract import file_offset, inspect_elf64
from ps5lab.globe_entry_probe import EXPECTED, KERNEL
from ps5lab.harness import ROOT, new_run, sha256
from ps5lab.paging_diagnostics import audit_saved_loader, paging_features
from ps5lab.paging_harness import PAGE, diagnose


CAPTURE = ROOT / 'evidence/globe700-sony-msr/execution'


def archived_json(name):
    return json.loads(gzip.decompress((CAPTURE / (name + '.json.gz')).read_bytes()))


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def stopped_registers(transcript):
    xml = ''
    for request, response in zip(transcript[::2], transcript[1::2]):
        command = request['send']
        prefix = 'qXfer:features:read:i386-64bit.xml:'
        if command.startswith(prefix):
            offset = int(command.removeprefix(prefix).split(',')[0], 16)
            chunk = response['receive']
            require(offset == len(xml) and chunk[0] in 'ml', 'Invalid QEMU register XML chunk')
            xml += chunk[1:]
            if chunk[0] == 'l':
                break
    require(transcript[-2] == {'send': 'g'}, 'Missing final RSP register reply')
    raw = bytes.fromhex(transcript[-1]['receive'])
    state = {}
    offset = 0
    for item in ET.fromstring(xml).findall('reg'):
        size = int(item.attrib['bitsize']) // 8
        name = item.attrib['name']
        require(len(raw) >= offset + size, f'Truncated RSP register {name}')
        state[name] = int.from_bytes(raw[offset:offset + size], 'little')
        offset += size
    return state


def verify(run_dir):
    report = archived_json('report')
    raw_state = stopped_registers(archived_json('gdb-transcript'))
    state = report['final_registers']
    require(all(raw_state[k] == v for k, v in state.items()), 'Report and final RSP registers disagree')
    hmp = report['stop_registers_hmp']
    qmp = archived_json('qmp')
    require(any(row.get('return') == hmp for row in qmp), 'Stopped HMP registers missing from QMP log')
    for name in ('rax', 'rip', 'cr0', 'cr2', 'cr3', 'cr4', 'efer'):
        match = re.search(rf'\b{name.upper()}=([0-9a-f]+)\b', hmp)
        require(match is not None and int(match[1], 16) == state[name], f'{name.upper()} differs between QMP and RSP')

    require(sha256(KERNEL) == EXPECTED, 'Original ELF identity differs')
    rip = state['rip']
    segments = [s for s in inspect_elf64(KERNEL)['program_headers'] if s['type'] == 1]
    at = file_offset(segments, rip, 3)
    with KERNEL.open('rb') as stream:
        stream.seek(at)
        code = stream.read(3)
    require(rip == 0xffffffff808c483f and code == bytes.fromhex('488b00'), 'Original frontier opcode differs')
    address, size = state['rax'], 8  # REX.W 8B /r with mod=00, reg=000, r/m=000: mov rax, [rax].
    dependency = report['dependency']
    require((rip, address, size, False) == tuple(dependency[k] for k in ('rip', 'address', 'size', 'write')),
            'Reported dependency disagrees with the original instruction and raw registers')
    require(report['steps'][-1]['after'] == state and not report['kernel_exception_vectors'],
            'Saved stop does not precede the dependent access')
    trace = (CAPTURE / 'qemu-trace.log').read_bytes()[report['trace_scope_offset_bytes']:]
    require(not re.search(rb'\bv=[0-9a-f]+ e=', trace), 'An exception appears in the original execution trace')

    run = run_dir or Path(report['run_dir'])
    plan = report['handoff']['plan']
    profiles = CAPTURE.parent / 'profiles'
    ram = json.loads((profiles / 'ram-report.json').read_bytes())
    cpu = json.loads((profiles / 'cpuid-hypervisor-profile.json').read_bytes())
    require(cpu['qemu_sha256'] == ram['qemu_sha256'] == report['qemu_sha256'] and
            sha256(profiles / 'cpuid-hypervisor-profile.json') == report['handoff']['cpuid_profile_sha256'],
            'Recorded CPUID, RAM and execution profiles disagree')
    width, support_1g = paging_features(cpu)
    e820_path = run / 'live-e820.bin'
    e820 = parse_e820(e820_path.read_bytes())
    require(sha256(e820_path) == ram['e820_sha256'] and e820 == ram['e820'], 'Live E820 differs from saved profile')
    initial_path = run / 'tables.bin'
    observed_path = CAPTURE / 'observed-tables.bin'
    loader = run / 'loader.bin'
    require(sha256(loader) == report['handoff']['loader_sha256'], 'Saved loader differs from handoff record')
    initial, observed = initial_path.read_bytes(), observed_path.read_bytes()
    require(observed == (run / observed_path.name).read_bytes(), 'Archived tables differ from QEMU run capture')
    comparison = audit_saved_loader(plan, loader.stat().st_size, initial, observed, state,
                                    width, e820, address, size, support_1g=support_1g)
    walk = comparison['captured_walk']['parts'][0]['walk']
    require(comparison['initial_walk'] == comparison['captured_walk'] and
            (walk['status'], walk['exception'], walk['error_code']) == ('not_present', 14, 0) and
            [(s['index'], s['entry_physical'], s['entry']) for s in walk['steps']] == [(256, 0x200800, 0)],
            'Expected absent PML4 entry disagrees with the saved tables')
    canonical_address = canonical(address, walk['linear_bits'])
    crosses_page = (address & (PAGE - 1)) + size > PAGE
    require(canonical_address and not crosses_page and walk['physical_address'] is None,
            'Unexpected frontier geometry or translation')

    low = 0x9b6c4
    identity = diagnose([(state['cr3'], observed)], state, width, low, size,
                        cpl=state['cs'] & 3, support_1g=support_1g)
    identity_walk = identity['parts'][0]['walk']
    require(identity['allowed'] and identity_walk['physical_address'] == low, 'Low identity control differs')
    reservation = next(r for r in plan['physical_reservations'] if r['start'] <= low < r['end'])
    proof = json.loads((CAPTURE.parent / 'independent-execution.json').read_bytes())
    require(proof['experimental_total_retired'] == report['verified_instruction_count'] == 17280,
            'Saved retirement counts disagree')

    return dict(schema='globe700-paging-frontier-comparison-v1', passed=True,
                source_hashes={k: sha256(path) for k, path in (
                    ('original_elf', KERNEL), ('loader', loader), ('initial_tables', initial_path),
                    ('observed_tables', observed_path), ('live_e820', e820_path),
                    ('report_archive', CAPTURE / 'report.json.gz'),
                    ('rsp_archive', CAPTURE / 'gdb-transcript.json.gz'),
                    ('qmp_archive', CAPTURE / 'qmp.json.gz'))},
                registers=dict(cr3_source='final QEMU g reply decoded by captured register XML; cross-checked with QMP info registers',
                               **{k: state[k] for k in ('rip', 'rax', 'cr0', 'cr2', 'cr3', 'cr4', 'efer', 'cs')}),
                access=dict(opcode=code.hex(), instruction='mov rax, qword ptr [rax]', address=address,
                            canonical=canonical_address, bytes=size, crosses_4k_page=crosses_page,
                            cpl=state['cs'] & 3, effective_permissions=None, physical_owner=None),
                snapshot=dict(physical_bits=width, support_1g=support_1g,
                              indices=[entry['index'] for entry in walk['indices']],
                              entries=walk['steps'], lower_levels_reachable=False, physical_address=None,
                              expected_exception=dict(vector=14, error_code=0, cr2=address),
                              actual_exception=None, instruction_retired=False),
                low_identity_control=dict(va=low, pa=identity_walk['physical_address'],
                                          reservation=reservation, authoritative_mpbs_bytes_available=False),
                loader=dict(initial_bytes_match=comparison['initial_bytes_match'],
                            hardware_ad_entries_changed=comparison['hardware_ad_entries_changed'],
                            initial_and_captured_frontier_walk_agree=True, **comparison['loader_audit']),
                saved_sony_retired=17280, new_sony_execution=False, runtime_correction_justified=False,
                remaining_contract='Original pre-entry MPBS bytes or verified producer, with actual physical ownership '
                                   'and the required early virtual mapping before native pmap initialization.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--run-dir', type=Path, help='Directory with the original QEMU run inputs')
    parser.add_argument('--output', type=Path, help='New JSON comparison file')
    args = parser.parse_args()
    report = verify(args.run_dir)
    output = args.output or new_run('globe-paging-frontier') / 'comparison.json'
    with output.open('x', encoding='utf-8') as stream:
        json.dump(report, stream, indent=2)
        stream.write('\n')
    print(json.dumps(dict(passed=True, output=str(output), **report['snapshot'])))


if __name__ == '__main__':
    main()
