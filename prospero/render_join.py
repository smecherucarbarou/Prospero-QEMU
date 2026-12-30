# SPDX-License-Identifier: MIT
"""Offline correlation of 7.00 PSM, compositor, driver and CP traces.

An ordered match is evidence for a candidate transfer. Only the CP payload
is complete. Neither its contents before submission nor pixel writes follow
from the join. Keep unmatched/reused slots visible in the report.
"""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import struct

from prospero.render_trace import Streams, driver_slots, fields


def correlate(monitor, log):
    direct = []
    driver = []
    queues = defaultdict(list)
    records, slots, fetches = (defaultdict(list) for _ in range(3))
    draws = []
    span = None
    missing = 0
    for line_no, line in enumerate(monitor, 1):
        if not line.startswith('hit name='):
            continue
        name = line.split()[1][5:]
        if name not in ('psm-draw-auto', 'psm-draw-indexed', 'psm-span', 'psm-direct',
                        'composite-direct', 'agc-direct-record', 'agc-driver-call'):
            continue
        d = fields(line)
        if name in ('psm-draw-auto', 'psm-draw-indexed'):
            draws.append(dict(kind=name, hit=d['n'], cursor=d.get('[rbx+0x1d8]')))
        elif name == 'psm-span':
            span = d
        elif name == 'psm-direct':
            base, dw = d['rdi'], d['rsi']
            prefix = None
            if '[rdi]' in d and '[rdi+8]' in d:
                prefix = struct.pack('<QQ', d['[rdi]'], d['[rdi+8]']).hex()
            direct.append(dict(hit=d['n'], line=line_no, base=base, dw=dw, prefix=prefix,
                               span=bool(span and span.get('[r12+0x788]') == base and
                                         span.get('[r12+0x1d8]') == base + 4 * dw),
                               preceding=draws))
            span, draws = None, []
        elif name == 'composite-direct' and direct:
            direct[-1].setdefault('composite', []).append(dict(line=line_no, hit=d['n']))
        elif name == 'agc-direct-record':
            if not all(k in d for k in ('[rcx]', '[rcx+8]', '[r13+0xa0]')):
                missing += 1
                continue
            size = d['[rcx+8]'] & 0xffffffff
            if size % 4:
                missing += 1
                continue
            records[d['[rcx]'], size // 4].append(dict(line=line_no, hit=d['n'],
                                                       pid=d['[r13+0xa0]'] & 0xffffffff))
        elif name == 'agc-driver-call':
            missing += max(0, d['r15'] - 8)
            for i, key in enumerate(driver_slots(d)):
                if key is None:
                    missing += 1
                else:
                    driver.append(key)
                    slots[key].append(dict(line=line_no, hit=d['n'], slot=i))

    groups = defaultdict(list)
    for row in direct:
        groups[row['base'], row['dw']].append(row)
    streams = Streams()
    for line in log:
        ib = streams.feed(line)
        if not ib:
            continue
        key = ib['base'], ib['dw']
        if ib['depth'] == 1:
            queues[ib['queue']].append(key)
        if key in groups:
            data = ib.pop('data')
            fetches[key].append(dict(**ib, prefix=data[:16].hex(),
                                     sha256=hashlib.sha256(data).hexdigest()))
    mismatches = []
    for key, rows in groups.items():
        rec, calls, payloads = records[key], slots[key], fetches[key]
        if not len(rows) == len(rec) == len(calls) == len(payloads):
            mismatches.append(dict(base=key[0], dw=key[1], hits=[r['hit'] for r in rows],
                                   records=rec, slots=calls, fetches=payloads))
            continue
        for row, record, slot, fetch in zip(rows, rec, calls, payloads):
            row.update(record=record, slot=slot, fetch=fetch,
                       ordered=(row['line'] < record['line'] < slot['line'] and
                                row['prefix'] == fetch['prefix']))
    joined = [row for row in direct if 'fetch' in row]
    monotone = all(a['record']['line'] < b['record']['line'] and
                   (a['slot']['line'], a['slot']['slot']) < (b['slot']['line'], b['slot']['slot']) and
                   a['fetch']['last'] < b['fetch']['first']
                   for a, b in zip(joined, joined[1:]))
    broken = any(streams.stats[k] for k in ('gap', 'replaced', 'faults')) or any(
        'budget exhausted' in k for k in streams.stats)
    # A full sequence match is a stronger cross-check than matched client
    # slots alone. Do not silently drop extra buffers or filter by VMID.
    exact = [queue for queue, keys in queues.items() if driver and keys == driver]
    return dict(transfers=direct, mismatches=mismatches, missing=missing,
                driver_slots=len(driver), direct_ibs={q: len(v) for q, v in queues.items()},
                exact_slot_sequences=exact if not (broken or streams.open or missing) else [],
                ordered=bool(direct and monotone and not broken and not streams.open and
                             not mismatches and not missing and
                             all(row['ordered'] for row in joined)),
                stats=streams.stats, incomplete=len(streams.open))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    args = parser.parse_args()
    with (args.run / 'monitor.log').open(errors='replace') as monitor, \
            (args.run / 'qemu.log').open(errors='replace') as log:
        print(json.dumps(correlate(monitor, log), indent=2))


if __name__ == '__main__':
    main()
