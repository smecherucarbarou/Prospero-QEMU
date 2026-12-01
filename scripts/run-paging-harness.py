"""Run authored paging guests or diagnose a saved physical-page snapshot."""

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from ps5lab.harness import ROOT, firmware_path, new_run, qemu_path, runtime_env, sha256, tool, write_json
from ps5lab.early_paging import NX
from ps5lab.paging_harness import PAGE, REGISTER_NAMES, PagingLayout, diagnose


ROOT_PA = 0x200000
TABLE_BYTES = 16 * PAGE
ALT_PA = ROOT_PA + TABLE_BYTES
RAM_BYTES = 64 << 20
TARGET = 0xffff800000004000
VALUE = bytes.fromhex('efbeaddebebafeca')
NEW_VALUE = bytes.fromhex('1032547698badcfe')
SENTINEL = 0xace0ace0ace0ace0
CASES = ('unmapped', 'valid', 'cross-page', 'large-2m', 'large-1g', 'nx', 'readonly',
         'cross-absent', 'cross-readonly', 'cr3-switch', 'invlpg', 'invlpg-unmap')
INVALIDATIONS = ('invlpg', 'invlpg-unmap')
FAULTS = {'unmapped': 0, 'nx': 17, 'readonly': 3, 'cross-absent': 0,
          'cross-readonly': 3, 'invlpg-unmap': 0}
RECORD = struct.Struct('<8s5Q')
REGISTERS = struct.Struct('<23Q')


def build_layout(case, ram, root=ROOT_PA):
    layout = PagingLayout([(0x100000, ram - 0x200000)], root, TABLE_BYTES)
    layout.reserve('guest', 0x100000, PAGE)
    layout.reserve('scratch', 0x110000, 2 * PAGE)
    layout.map(0x100000, 'guest', executable=True)
    for at in range(0, 2 * PAGE, PAGE):
        layout.map(0x110000 + at, 'scratch', offset=at, writable=True)
    for at in range(0, TABLE_BYTES, PAGE):
        layout.map(root + at, 'tables', offset=at, writable=case in INVALIDATIONS)
    if case == 'cr3-switch':
        other = ALT_PA if root == ROOT_PA else ROOT_PA
        layout.reserve('other-tables', other, TABLE_BYTES)
        for at in range(0, TABLE_BYTES, PAGE):
            layout.map(other + at, 'other-tables', offset=at)
    if case == 'unmapped':
        layout.reserve('neighbor', 0x400000, PAGE)
        layout.map(TARGET + PAGE, 'neighbor')  # The access itself ends at an absent PT entry.
    elif case in ('valid', 'nx', 'readonly', 'cr3-switch', *INVALIDATIONS):
        # A concrete instruction byte backs the denied fetch.
        data = b'\xf4' if case == 'nx' else VALUE
        layout.reserve('data', 0x400000, PAGE, data)
        if case in ('cr3-switch', 'invlpg'):
            layout.reserve('replacement', 0x500000, PAGE, NEW_VALUE + bytes(PAGE - len(NEW_VALUE)))
        layout.map(TARGET, 'data' if root == ROOT_PA else 'replacement')
    elif case.startswith('cross-'):
        layout.reserve('first', 0x402000, PAGE, bytes(PAGE - 4) + VALUE[:4])
        layout.map(TARGET, 'first', writable=True)
        if case != 'cross-absent':
            layout.reserve('second', 0x800000, PAGE, VALUE[4:] + bytes(PAGE - 4))
            layout.map(TARGET + PAGE, 'second')
    elif case in ('large-2m', 'large-1g'):
        size = 1 << (21 if case == 'large-2m' else 30)
        pa = 0x800000 if case == 'large-2m' else 0x40000000
        layout.reserve('large-data', pa, size, bytes(0x1234) + VALUE)
        layout.map(0xffff800040000000, 'large-data', size=size)
    return layout


def qemu_faults(trace, rip):
    pattern = (r'v=([0-9a-f]+) e=([0-9a-f]+) i=\d+ cpl=\d+ '
               r'IP=[0-9a-f]+:([0-9a-f]+).*?\bCR2=([0-9a-f]+)')
    return [dict(vector=int(v, 16), error_code=int(e, 16), rip=int(ip, 16), cr2=int(cr2, 16))
            for v, e, ip, cr2 in re.findall(pattern, trace, re.I) if int(ip, 16) == rip]


def decode_capture(raw, captured_table_bytes):
    header_bytes = RECORD.size + 2 * REGISTERS.size
    if len(raw) != header_bytes + captured_table_bytes:
        raise ValueError('Incomplete or malformed guest capture')
    magic, vector, error, access_rip, complete, phys_bits = RECORD.unpack_from(raw)
    if magic != b'PGTEST01' or complete not in (1, 2) or not 32 <= phys_bits <= 52:
        raise ValueError('Invalid guest capture header')
    before, after = (dict(zip(REGISTER_NAMES, REGISTERS.unpack_from(raw, offset)))
                     for offset in (RECORD.size, RECORD.size + REGISTERS.size))
    return vector, error, access_rip, phys_bits, before, after, raw[header_bytes:], complete


def run_case(case, out, qemu, nasm, firmware, cpu):
    address = (0xffff800040001234 if case.startswith('large-') else
               TARGET + (PAGE - 4 if case.startswith('cross-') else 0))
    ram = (2112 << 20) if case == 'large-1g' else RAM_BYTES
    access = {'readonly': 'write', 'cross-readonly': 'write', 'nx': 'execute'}.get(case, 'read')
    layout = build_layout(case, ram)
    alternate = build_layout(case, ram, ALT_PA) if case == 'cr3-switch' else None
    tables_before = bytes(layout.tables) + (bytes(alternate.tables) if alternate else b'')
    active_root = ALT_PA if alternate else ROOT_PA
    control_template = dict(cr0=0x80010033, cr3=ROOT_PA, cr4=0x20, efer=0xd00)
    pte_physical = 0
    expected_tables = bytearray(tables_before)
    replacement = 0 if case == 'invlpg-unmap' else 0x500000 | NX | 1
    if case in INVALIDATIONS:
        walk = diagnose([(ROOT_PA, tables_before)], control_template, 40, address, 8)
        pte_physical = walk['parts'][0]['walk']['steps'][-1]['entry_physical']
        struct.pack_into('<Q', expected_tables, pte_physical - ROOT_PA, replacement)
    source = ROOT / 'guest/boot/paging-harness.asm'
    binary = out / 'guest.bin'
    settings = dict(TABLE_ROOT=ROOT_PA, CAPTURE_TABLE_BYTES=len(tables_before), TARGET_VA=address,
                    ALT_ROOT=ALT_PA if alternate else 0, PTE_ADDRESS=pte_physical,
                    REPLACEMENT_PTE=replacement, TEST_1G=int(case == 'large-1g'),
                    ACCESS_KIND={'read': 1, 'write': 2, 'execute': 3}[access],
                    MEASURE_RIP=address if access == 'execute' else 'access')
    subprocess.run([nasm, '-Werror', '-f', 'bin', *(f'-D{k}={v}' for k, v in settings.items()),
                    str(source), '-o', str(binary)], check=True, timeout=15)
    image = binary.read_bytes()
    operation_rip, next_rip = struct.unpack_from('<QQ', image, 32)
    access_rip = address if access == 'execute' else operation_rip
    opcode = bytes.fromhex({'read': '488b07', 'write': '488907', 'execute': 'ffe7'}[access])
    if len(image) > PAGE or image[operation_rip - 0x100000:next_rip - 0x100000] != opcode:
        raise ValueError('Guest exceeds its owned page or labels do not enclose the test operation')
    table_file = out / 'tables-before.bin'
    table_file.write_bytes(tables_before)
    argv = [qemu, '-L', firmware, '-machine', 'pc', '-accel', 'tcg,thread=single', '-cpu', cpu,
            '-m', str(ram >> 20), '-smp', '1', '-nodefaults', '-no-user-config', '-nic', 'none',
            '-display', 'none', '-monitor', 'none', '-serial', 'none', '-no-reboot', '-kernel', str(binary),
            '-chardev', 'file,id=probe,path=capture.bin', '-device', 'isa-debugcon,iobase=0x1830,chardev=probe',
            '-device', 'isa-debug-exit,iobase=0xf4,iosize=4', '-d', 'int', '-D', 'qemu-trace.log']

    def load(path, physical):
        escaped = str(path).replace(',', ',,')
        argv.extend(['-device', f'loader,file={escaped},addr={physical:#x},force-raw=on'])

    load(table_file, ROOT_PA)
    for name, data in layout.payloads.items():
        path = out / (name + '.bin')
        path.write_bytes(data)
        load(path, layout.allocations[name].start)
    write_json(out / 'launch.json', dict(argv=argv, qemu_sha256=sha256(qemu), guest_sha256=sha256(binary),
                                         guest_source_sha256=sha256(source), nasm_defines=settings))
    with (out / 'stderr.log').open('wb') as log:
        process = subprocess.run(argv, cwd=out, env=runtime_env(), stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL, stderr=log, timeout=20)
    if process.returncode != 33:
        raise RuntimeError(f'Guest {case} did not reach its exit port: {process.returncode}; {out}')
    vector, error, reported_rip, bits, before, after, tables, complete = decode_capture(
        (out / 'capture.bin').read_bytes(), len(tables_before))
    (out / 'tables-after.bin').write_bytes(tables)
    if complete == 2:
        if case != 'large-1g':
            raise ValueError('Unexpected CPUID skip')
        report = dict(case=case, passed=False, skipped='guest CPUID lacks PDPE1GB', rip=None,
                      virtual_address=address, ram_bytes=ram, retired=False, exception=None, checks={})
        write_json(out / 'report.json', report)
        return report
    size = 1 if access == 'execute' else 8
    supports_1g = bool(before['r10'] & (1 << 26))
    snapshot = dict(schema='ps5lab-paging-snapshot-v1', regions=[dict(physical=ROOT_PA, file='tables-after.bin')],
                    registers=before, physical_bits=bits, support_1g=supports_1g,
                    address=address, size=size, access=access)
    write_json(out / 'snapshot.json', snapshot)
    prediction = diagnose([(ROOT_PA, expected_tables)], before, bits, address, size,
                          access=access, support_1g=supports_1g)
    observed_walk = diagnose([(ROOT_PA, tables)], before, bits, address, size,
                             access=access, support_1g=supports_1g)
    trace_faults = qemu_faults((out / 'qemu-trace.log').read_text(errors='replace'), access_rip)
    exception = None if vector == (1 << 64) - 1 else dict(vector=vector, error_code=error, cr2=after['cr2'])
    retired = exception is None and after['rip'] == next_rip
    checks = dict(instruction_identity=(reported_rip == before['rip'] == access_rip),
                  read_operands=(before['rdi'] == address and before['rax'] == SENTINEL),
                  active_cr3=(before['cr3'] == after['cr3'] == active_root),
                  stable_unrelated_gprs=all(before[k] == after[k] for k in REGISTER_NAMES[1:16]),
                  stable_page_tables=all(a == b or (a & 1 and not ((a ^ b) & ~0x60) and not (a & ~b & 0x60))
                      for (a,), (b,) in zip(struct.iter_unpack('<Q', expected_tables), struct.iter_unpack('<Q', tables))))
    parts = prediction['parts']
    expected_exception = None
    expected_value = None
    if case in FAULTS:
        status = 'not_present' if FAULTS[case] == 0 else 'protection'
        fault_va = address + (4 if case.startswith('cross-') else 0)
        expected_exception = dict(vector=14, error_code=FAULTS[case], cr2=fault_va)
        fault = parts[-1]['walk']
        checks.update(denied_walk=(not prediction['allowed'] and fault['status'] == status
                                   and fault['error_code'] == FAULTS[case] and fault['virtual_address'] == fault_va
                                   and (status != 'not_present' or fault['missing_entry']['shift'] == 12)),
                      real_page_fault=(exception == expected_exception and
                                       trace_faults == [dict(**expected_exception, rip=access_rip)]),
                      did_not_retire=(not retired and after['rip'] == access_rip and after['rax'] == SENTINEL))
        # For faulting ranges, record why each half did or did not translate.
        if case == 'cross-readonly':
            writes = [part['walk'] for part in parts]
            checks['first_writable_second_readonly'] = (
                writes[0]['access_allowed'] and writes[0]['effective_writable'] and
                not writes[1]['access_allowed'] and not writes[1]['effective_writable'])
    else:
        expected_value = int.from_bytes(NEW_VALUE if case in ('cr3-switch', 'invlpg') else VALUE, 'little')
        expected_pas = {'cross-page': [0x402ffc, 0x800000], 'large-2m': [0x801234], 'large-1g': [0x40001234],
                        'cr3-switch': [0x500000], 'invlpg': [0x500000]}.get(case, [0x400000])
        page_size = {'large-2m': 1 << 21, 'large-1g': 1 << 30}.get(case, PAGE)
        checks.update(read_retired=retired and not trace_faults and after['rax'] == expected_value,
                      physical_translation=(prediction['allowed'] and [p['walk']['physical_address'] for p in parts] == expected_pas),
                      hardware_accessed_each_leaf=all(p['walk']['steps'][-1]['accessed']
                                                      for p in observed_walk['parts']),
                      access_permissions=([p['walk']['effective_writable'] for p in parts] == ([True, False] if case == 'cross-page' else [False])
                          and all(p['walk']['effective_nx'] and not p['walk']['effective_user'] for p in parts)),
                      expected_leaf_size=all(p['walk']['page_size'] == page_size for p in parts))
    if case.startswith('cross-'):
        checks['split_four_plus_four'] = [p['bytes'] for p in parts] == [4, 4]
    primed_walk = None
    if case in ('cr3-switch', *INVALIDATIONS):
        primed = diagnose([(ROOT_PA, tables_before)], dict(before, cr3=ROOT_PA),
                          bits, address, size, support_1g=supports_1g)
        primed_walk = primed['parts'][0]['walk']
        checks['old_translation_primed'] = (before['r8'] == int.from_bytes(VALUE, 'little') and
                                           before['r9'] == ROOT_PA and primed_walk['physical_address'] == 0x400000)
    if case == 'large-1g':
        checks['cpuid_pdpe1gb'] = bool(before['r10'] & (1 << 26))
    report = dict(case=case, passed=all(checks.values()), checks=checks, rip=access_rip, cr3=before['cr3'],
                  virtual_address=address, access=access, operation_rip=operation_rip, retired=retired,
                  exception=exception, qemu_exception_trace=trace_faults,
                  expectation=dict(exception=expected_exception, rax=expected_value, retired=case not in FAULTS),
                  test_payloads={name: dict(physical=layout.allocations[name].start, bytes=len(data),
                      nonzero_suffix=data.rstrip(b'\0')[-8:].hex()) for name, data in layout.payloads.items()},
                  registers_before=before, registers_after=after, prediction=prediction,
                  observed_walk=observed_walk, primed_walk=primed_walk,
                  ram_bytes=ram, allowed_allocation_ranges=layout.ram,
                  allocations=[vars(x) for x in layout.allocations.values()],
                  initial_cr3=ROOT_PA, explicit_pte_replacement=dict(physical=pte_physical, value=replacement) if pte_physical else None,
                  qemu_exit_code=process.returncode)
    write_json(out / 'report.json', report)
    return report


def integer(value):
    return int(value, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest='action', required=True)
    live = actions.add_parser('run')
    live.add_argument('--qemu', type=Path)
    live.add_argument('--firmware-dir', type=Path)
    live.add_argument('--output', type=Path)
    live.add_argument('--case', choices=(*CASES, 'all'), default='all')
    live.add_argument('--cpu', default='EPYC')
    offline = actions.add_parser('inspect')
    offline.add_argument('snapshot', type=Path)
    offline.add_argument('--address', type=integer)
    offline.add_argument('--size', type=integer)
    offline.add_argument('--access', choices=('read', 'write', 'execute'))
    offline.add_argument('--cpl', type=int, choices=range(4))
    args = parser.parse_args()
    if args.action == 'inspect':
        snapshot = json.loads(args.snapshot.read_text(encoding='utf-8'))
        if snapshot.get('schema') != 'ps5lab-paging-snapshot-v1':
            parser.error('Unrecognized snapshot schema')
        regions = [(r['physical'], (args.snapshot.parent / r['file']).read_bytes()) for r in snapshot['regions']]
        registers = snapshot['registers']
        result = diagnose(regions, registers, snapshot['physical_bits'],
                          args.address if args.address is not None else snapshot['address'],
                          args.size if args.size is not None else snapshot['size'],
                          access=args.access or snapshot.get('access', 'read'),
                          cpl=args.cpl if args.cpl is not None else registers.get('cs', 0) & 3,
                          support_1g=snapshot.get('support_1g', True))
        print(json.dumps(result, indent=2))
        return 0

    qemu = qemu_path(args.qemu)
    version = subprocess.run([qemu, '--version'], check=True, env=runtime_env(),
                             capture_output=True, text=True, timeout=10).stdout.splitlines()[0]
    firmware = firmware_path(args.firmware_dir)
    nasm = tool('nasm', [])
    output = args.output.resolve() if args.output else new_run('x86-paging-harness')
    if args.output:
        output.mkdir(parents=True, exist_ok=False)
    rows = []
    for case in (CASES if args.case == 'all' else (args.case,)):
        target = output / case
        target.mkdir()
        try:
            result = run_case(case, target, qemu, nasm, firmware, args.cpu)
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
            result = dict(case=case, passed=False, error=f'{type(error).__name__}: {error}')
            write_json(target / 'report.json', result)
        fields = ('case', 'passed', 'rip', 'virtual_address', 'retired', 'exception', 'checks', 'skipped', 'error')
        rows.append({key: result[key] for key in fields if key in result})
    skipped = sum('skipped' in row for row in rows)
    passed = sum(row['passed'] for row in rows)
    failed = len(rows) - passed - skipped
    summary = dict(passed=failed == 0, totals=dict(passed=passed, failed=failed, skipped=skipped),
                   qemu_version=version, qemu_sha256=sha256(qemu), cpu=args.cpu, cases=rows, output=str(output))
    write_json(output / 'summary.json', summary)
    print(json.dumps(summary, indent=2))
    return int(not summary['passed'])


if __name__ == '__main__':
    sys.exit(main())
