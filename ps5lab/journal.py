"""Indexed JSONL histories: record-sized RAM, disk-backed array semantics."""
import itertools
import json
from pathlib import Path
import struct

MAX_RECORD = 16 << 20
_EMPTY=object()


class JournalView(list):
    # list ancestry lets stdlib json.dump stream this as a normal JSON array.
    def __init__(self, journal, indices):
        self.journal=journal; self.indices=indices
    def __len__(self):return len(self.indices)
    def __iter__(self):return self.journal.iter_indices(self.indices)
    def __reversed__(self):return self.journal.iter_indices(self.indices[::-1])
    def __getitem__(self,key):
        indices=self.indices[key]
        return JournalView(self.journal,indices) if isinstance(key,slice) else self.journal[indices]
    def __eq__(self,other):
        sentinel=object()
        return all(a==b for a,b in itertools.zip_longest(self,other,fillvalue=sentinel))
    def __ne__(self,other):return not self==other


class JsonJournal(JournalView):
    """Append-only history. The pending record retains immediate caller edits.

    Data and its fixed-width offset index are never held as an in-memory list.
    Source JSONL is authoritative; the index can be rebuilt after interruption.
    """
    def __init__(self,path):
        self.path=Path(path); self.index_path=self.path.with_suffix(self.path.suffix+'.idx')
        self.count=0; self.stream=None; self.index=None; self.pending=_EMPTY; self.closed=False
        self.journal=self
    @property
    def indices(self):return range(self.count)
    def append(self,item):
        if self.closed:raise RuntimeError('JSON journal is closed')
        self._commit_pending()
        self.pending=item; self.count+=1
    def _commit_pending(self):
        if self.pending is _EMPTY:return
        raw=(json.dumps(self.pending,separators=(',',':'))+'\n').encode('utf-8')
        if len(raw)>MAX_RECORD:raise ValueError('JSON journal record exceeds bounded record limit')
        if self.stream is None:
            self.stream=self.path.open('xb'); self.index=self.index_path.open('xb')
        self.index.write(struct.pack('<Q',self.stream.tell())); self.stream.write(raw)
        self.pending=_EMPTY
    def flush(self):
        self._commit_pending()
        if self.stream is not None:self.stream.flush(); self.index.flush()
    def close(self):
        self.flush()
        if self.stream is not None:self.stream.close(); self.index.close(); self.stream=None; self.index=None
        self.closed=True
    def __getitem__(self,key):
        if isinstance(key,slice):return JournalView(self,self.indices[key])
        key=self.indices[key]
        return next(self.iter_indices(range(key,key+1)))
    def iter_indices(self,indices):
        self.flush()
        if not indices:return
        with self.path.open('rb') as source, self.index_path.open('rb') as offsets:
            for index in indices:
                offsets.seek(index*8); raw=offsets.read(8)
                if len(raw)!=8:raise ValueError('Truncated JSON journal index')
                source.seek(struct.unpack('<Q',raw)[0]); raw=source.readline(MAX_RECORD+1)
                if not raw.endswith(b'\n') or len(raw)>MAX_RECORD:raise ValueError('Truncated or oversized JSON journal record')
                yield json.loads(raw)
    def write_json(self,path):
        from .harness import write_json
        self.close(); write_json(path,self)

    @classmethod
    def existing(cls,path,count):
        journal=cls(path);journal.count=count;journal.closed=True
        if count and (not journal.path.is_file() or journal.index_path.stat().st_size!=8*count):
            raise ValueError('Incomplete preserved journal index')
        if count:journal[-1]  # Validate the final complete record.
        return journal


class JournalChain(JournalView):
    """Read preserved segment histories and append exclusively to a new segment."""
    def __init__(self,previous,path):
        self.journals=[JsonJournal.existing(Path(p),n) for p,n in previous]+[JsonJournal(path)]
        self.journal=self
    @property
    def indices(self):return range(sum(len(j) for j in self.journals))
    def append(self,item):self.journals[-1].append(item)
    def close(self):
        for journal in self.journals:journal.close()
    def __iter__(self):
        for journal in self.journals:yield from journal
    def __reversed__(self):
        for journal in reversed(self.journals):yield from reversed(journal)
    def __getitem__(self,key):
        if isinstance(key,slice):return JournalView(self,self.indices[key])
        index=self.indices[key]
        for journal in self.journals:
            if index<len(journal):return journal[index]
            index-=len(journal)
        raise IndexError(key)
    def iter_indices(self,indices):
        for index in indices:yield self[index]
    def sources(self):return [(str(j.path),len(j)) for j in self.journals]


def journal_to_json(source,destination):
    """Recover complete records; reject incomplete input before publishing."""
    from .artifacts import atomic_output
    with atomic_output(destination,'w',encoding='utf-8') as (output,_):
        count=0
        with Path(source).open('rb') as records:
            while raw:=records.readline(MAX_RECORD+1):
                if len(raw)>MAX_RECORD or not raw.endswith(b'\n'):raise ValueError('Incomplete journal record')
                item=json.loads(raw)
                output.write('[\n' if count==0 else ',\n')
                output.write('\n'.join('  '+line for line in json.dumps(item,indent=2).splitlines()))
                count+=1
        output.write('\n]\n' if count else '[]\n')
