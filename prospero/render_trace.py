# SPDX-License-Identifier: MIT
"""Reconstruct complete IBs from CP fetches and sample candidate CB0 after a fence.

Run on the host with python -m prospero.render_trace RUN NEW_OUTPUT [--follow].
Offline replay never opens QMP. A live sample can race subsequent GPU work.
"""
import argparse
from collections import Counter, defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import re
import struct
import tempfile
import time

from prospero.render_capture import describe, gcvm_context, gcvm_extents, packets, read_gcvm


def fields(line):
    return {k: int(v, 16 if v.startswith('0x') else 10)
            for k, v in re.findall(r'(\S+)=(0x[\da-f]+|-?\d+)', line)}


def driver_slots(d):
    """Return each probed (VA, DW) or None for an unreadable slot."""
    for i in range(min(8, d['r15'])):
        ptr = '[r14]' if not i else f'[r14+{8 * i:#x}]'
        sizes = '[r13]' if i < 2 else f'[r13+{8 * (i // 2):#x}]'
        if ptr in d and sizes in d:
            yield d[ptr], (d[sizes] >> (32 * (i % 2))) & 0xffffffff
        else:
            yield None


class Streams:
    """Track independent queues and IB levels. Data contains fetched words only."""
    def __init__(self):
        self.open = {}
        self.draws = []
        self.stats = Counter()

    def finish(self, key):
        ib = self.open.pop(key)
        ib.pop('_skip', None)
        ib.pop('_cursor')
        ib['events'] = describe(ib['data'])
        # Map packed offsets back to the original IB. Each subsequent
        # hole starts at an offset already adjusted for previous holes.
        for hole in ib.get('skipped', ()):
            for event in ib['events']:
                if event['pos'] >= hole['pos']:
                    event['pos'] += hole['dw']
        self.stats['complete'] += 1
        return ib

    def skip(self, ib, end):
        ib.setdefault('skipped', []).append(dict(pos=ib['_cursor'], dw=end - ib['_cursor']))
        self.stats['skipped-dw'] += end - ib['_cursor']
        ib['_cursor'] = end

    def feed(self, line):
        if 'prospero-cp: ' not in line:
            return
        text = line.split('prospero-cp: ', 1)[1].strip()
        if text.startswith('draw-result '):
            result = fields(text)
            result['result'] = text.split(' result=', 1)[1].split()[0]
            self.draws.append(result)
            return
        if not text.startswith('pm4 '):
            if 'budget exhausted' in text or text.startswith('trace-enabled '):
                self.stats[text] += 1
            return
        head, raw = text.split(' words=')
        meta = fields(head)
        queue = head.split()[1]
        depth, pos, size = meta['depth'], meta['pos'], meta['dw']
        key = queue, depth
        self.stats['packets'] += 1
        self.stats[f'depth-{depth}'] += 1
        draws, self.draws = self.draws, []
        if any(d['packet'] != meta['packet'] or d['vmid'] != meta['vmid'] for d in draws):
            raise ValueError('unpaired draw result')
        if meta['rc'] != 1:
            self.open.pop(key, None)
            self.stats['faults'] += 1
            return
        if not depth:
            # A direct IB can end with a conditional skip. Require a
            # contiguous return to the ring before accepting that tail.
            child = self.open.get((queue, 1))
            if (child and child.get('_skip') == child['dw'] and
                    child['last'] + 1 == meta['packet']):
                self.skip(child, child['dw'])
                return self.finish((queue, 1))
            return
        if len(raw) % 8 or not 8 <= len(raw) <= 0x4001 * 8:
            raise ValueError('invalid PM4 word count')
        data = b''.join(struct.pack('<I', int(raw[i:i + 8], 16))
                        for i in range(0, len(raw), 8))
        decoded = list(packets(data))
        if len(decoded) != 1:
            raise ValueError('expected one packet')
        if pos == 0:
            if key in self.open:
                self.stats['replaced'] += 1
            self.open[key] = dict(queue=queue, depth=depth, base=meta['base'],
                                  vmid=meta['vmid'], dw=size, first=meta['packet'],
                                  draws=[], data=bytearray(), _cursor=0)
        ib = self.open.get(key)
        if (ib and ib.get('_skip') == pos and ib['last'] + 1 == meta['packet'] and
                all(ib[k] == meta[k] for k in ('base', 'vmid', 'dw'))):
            self.skip(ib, pos)
        if (not ib or ib['_cursor'] != pos or pos + len(data) // 4 > size or
                any(ib[k] != meta[k] for k in ('base', 'vmid', 'dw'))):
            self.stats['gap'] += 1
            self.open.pop(key, None)
            return
        ib['data'].extend(data)
        ib['draws'].extend(dict(d, pos=pos) for d in draws)
        ib['last'] = meta['packet']
        ib['_cursor'] = pos + len(data) // 4
        ib.pop('_skip', None)
        _, op, words = decoded[0]
        if op == 0x22 and len(words) >= 5 and words[4] & 0x3fff:
            ib['_skip'] = min(size, ib['_cursor'] + (words[4] & 0x3fff))
        if ib['_cursor'] == size:
            return self.finish(key)


def sample(qmp, folder, vmid, target, fence):
    """Read a 64 KiB guest RAM prefix. A fence need not write back host images."""
    def ram_layout():
        return json.loads(qmp.cmd('qom-get', path='/machine', property='uma-ram-layout'))

    layout = ram_layout()
    # The PCI hole varies with max-ram-below-4g. Only accept complete
    # FlatView slices of the shared block, retaining the low BIOS exclusion.
    ranges = [(max(0x100000, base), base + size, offset - base)
              for base, size, offset in layout['ranges']
              if 0 <= offset < offset + size <= layout['ram_bytes']]

    def prop(name):
        return qmp.cmd('qom-get', path='/machine/prospero-gpu', property=name)

    def context():
        return gcvm_context({off: v for off, v, *_ in json.loads(prop('register-state'))}, vmid)

    def backing(pa, n):
        for start, end, delta in ranges:
            if start <= pa < pa + n <= end:
                return pa + delta
        raise ValueError('outside guest RAM')

    def read(pa, n):
        backing(pa, n)
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            path = Path(temp).resolve() / 'ram'
            qmp.cmd('pmemsave', val=pa, size=n, filename=str(path))
            return path.read_bytes()

    ctx = context()

    def check():
        data, spans = read_gcvm(read, ctx, fence['fence'], fence['size'])
        if int.from_bytes(data, 'little') != fence['expected']:
            raise ValueError('fence mismatch or reuse')
        return spans

    fence_extents = check()
    before = prop('scanout')
    data, extents = read_gcvm(read, ctx, target, 65536)
    after = prop('scanout')
    # In-place PTE updates can preserve the root, RAM layout and fence
    # value. Rewalk the surface without copying its payload a second time.
    if gcvm_extents(read, ctx, target, len(data)) != extents:
        raise ValueError('surface mapping changed')
    if check() != fence_extents:
        raise ValueError('fence mapping changed')
    if context() != ctx:
        raise ValueError('GCVM context changed')
    if ram_layout() != layout:
        raise ValueError('shared RAM layout changed')
    return data, dict(extents=extents, context=ctx, before=before, after=after,
                      source='guest-ram', ram_layout=layout, fence_extents=fence_extents,
                      backing_extents=[[backing(pa, n), n] for pa, n in extents],
                      fence_backing_extents=[[backing(pa, n), n] for pa, n in fence_extents],
                      byte_max=[max(data[i::4]) for i in range(4)])


class Observer:
    def __init__(self, folder, capture=None, limit=8):
        self.folder = folder
        self.capture = capture
        self.limit = limit
        self.counts = Counter()
        self.pending = {}
        self.signatures = defaultdict(list)
        self.records = defaultdict(list)
        self.descriptors = defaultdict(list)
        self.streams = Streams()
        self.serial = 0

    def record(self, event, **info):
        with (self.folder / 'events.jsonl').open('a') as f:
            print(json.dumps(dict(event=event, time=time.time(), **info)), file=f)

    def monitor(self, line):
        if line.startswith('hit name=psm-direct '):
            d = fields(line)
            prefix = struct.pack('<QQ', d['[rdi]'], d['[rdi+8]'])
            self.signatures[d['rdi'], d['rsi'], prefix].append(d['n'])
        elif line.startswith('hit name=agc-direct-record '):
            d = fields(line)
            self.records[d['[rcx]'], d['[rcx+8]'] & 0xffffffff].append(
                dict(hit=d['n'], pid=d['[r13+0xa0]'] & 0xffffffff))
        elif line.startswith('hit name=agc-driver-call '):
            d = fields(line)
            for i, slot in enumerate(driver_slots(d)):
                if slot is not None:
                    self.descriptors[slot].append(dict(hit=d['n'], slot=i))
                else:
                    self.streams.stats['missing-slot'] += 1

    def save(self, kind, data, **info):
        self.serial += 1
        path = self.folder / f'{kind}-{self.serial:04}.bin.gz'
        with path.open('xb') as f:
            f.write(gzip.compress(data, mtime=0))
        self.record(kind, file=path.name, sha256=hashlib.sha256(data).hexdigest(), **info)
        self.counts[kind] += 1

    def consume(self, ib):
        data = ib.pop('data')
        key = ib['queue'], ib['vmid']
        hits = self.signatures.get((ib['base'], ib['dw'], bytes(data[:16])))
        if hits:
            ib['candidate_hits'] = list(hits)
            ib['candidate_records'] = self.records.get((ib['base'], 4 * ib['dw']), [])
            ib['candidate_slots'] = self.descriptors.get((ib['base'], ib['dw']), [])
            kind = 'draw' if any(d['result'] == 'completed' for d in ib['draws']) else 'other'
            if self.counts[kind] < self.limit:
                self.save(kind, data, **ib)
            else:
                self.streams.stats[kind + '-limited'] += 1
        if not self.capture or self.counts['surface'] >= self.limit:
            return
        # A later release may be in a separate IB. Keep queue/VMID and
        # packet order, never assign an earlier fence to a subsequent draw.
        # This observer runs after the complete IB was consumed. A later
        # release can already have overwritten all or part of the word.
        # Retain original event positions even for conditionally sparse IBs.
        overwritten = set()
        written = set()
        for event in reversed(ib['events']):
            if 'fence' in event and not event['predicated']:
                span = range(event['fence'], event['fence'] + event['size'])
                if not written.isdisjoint(span):
                    overwritten.add(event['pos'])
                written.update(span)
        for event in ib['events']:
            if 'draw' in event:
                for draw in ib['draws']:
                    if draw['pos'] == event['pos'] and draw['result'] == 'completed' and draw['cb0']:
                        if key in self.pending:
                            self.record('superseded', pending=self.pending.pop(key))
                        if hits:
                            self.pending[key] = dict(queue=key[0], draw=draw, hits=list(hits))
            if 'fence' in event and not event['predicated'] and key in self.pending:
                if event['pos'] in overwritten:
                    self.streams.stats['overwritten-release'] += 1
                    continue
                pending = self.pending.pop(key)
                info = dict(**pending, fence=event, release_ib=ib['base'], last=ib['last'])
                try:
                    raw, detail = self.capture(key[1], pending['draw']['cb0'], event)
                    self.save('surface', raw, **info, **detail)
                except Exception as exc:
                    self.record('capture-failed', error=str(exc), **info)
                if self.counts['surface'] >= self.limit:
                    break

    def line(self, line):
        try:
            self.monitor(line)
            ib = self.streams.feed(line)
            if ib:
                self.consume(ib)
        except (ValueError, KeyError, IndexError, TypeError, OSError, struct.error) as exc:
            self.streams.open.clear()
            self.streams.draws.clear()
            self.pending.clear()
            self.record('error', error=str(exc), line=line[:256])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('folder', type=Path)
    parser.add_argument('--follow', action='store_true')
    args = parser.parse_args()
    run = args.run
    args.folder.mkdir()
    port = None
    if args.follow:
        from prospero.run import Qmp
        port = json.loads(run.with_suffix('.recipe.json').read_text())['observation_port']
        argv = json.loads((run / 'command.json').read_text())['argv']
        if (f'tcp:127.0.0.1:{port},server=on,wait=off' not in argv or
                'memory-backend-ram,id=ram,size=17179869184' not in argv or
                (run / 'summary.json').exists()):
            raise ValueError('expected live 16 GiB run and matching observation port')

    def capture(vmid, target, fence):
        q = Qmp(port, 3)
        try:
            return sample(q, args.folder, vmid, target, fence)
        finally:
            q.sock.close()

    observer = Observer(args.folder, capture if port else None)
    observer.record('start', live=bool(port))
    with (run / 'monitor.log').open('rb') as monitor, (run / 'qemu.log').open('rb') as log:
        while True:
            done = not port or (run / 'summary.json').exists()
            for f in (monitor, log):
                while True:
                    pos = f.tell()
                    line = f.readline()
                    if not line.endswith(b'\n'):
                        f.seek(pos)
                        if line and done:
                            observer.record('truncated', file=f.name, offset=pos)
                        break
                    observer.line(line.decode('ascii', 'replace'))
            if done:
                break
            time.sleep(.15)
    streams = observer.streams
    observer.record('end', stats=streams.stats, saved=observer.counts,
                    incomplete=len(streams.open), pending=len(observer.pending))
    if not streams.stats['packets']:
        raise SystemExit('no PM4 fetches recorded')


if __name__ == '__main__':
    main()
