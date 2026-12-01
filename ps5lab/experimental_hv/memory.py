"""Owned guest-memory capabilities. Validation precedes every planned write."""
from dataclasses import dataclass


@dataclass(frozen=True)
class Region:
    start: int
    size: int
    owner: str
    readable: bool=True
    writable: bool=False


class MemoryFault(ValueError):
    def __init__(self,status,reason):super().__init__(reason);self.status=status


class GuestMemory:
    def __init__(self,regions,reader=None):
        self.reader=reader
        self.regions=tuple(sorted(regions,key=lambda r:r.start))
        for r in self.regions:
            if r.start<0 or r.size<=0 or r.start+r.size>1<<64 or not r.owner:raise ValueError('Invalid owner geometry')
        if any(a.start+a.size>b.start for a,b in zip(self.regions,self.regions[1:])):raise ValueError('Overlapping ownership')

    def validate(self,address,size,*,write=False,owner='lab-guest',limit=256):
        if type(address) is not int or type(size) is not int or not 1<=size<=limit or not 0<=address<address+size<=1<<64:
            raise MemoryFault(0x1001,'Invalid/bounded range')
        region=next((r for r in self.regions if r.start<=address and address+size<=r.start+r.size),None)
        if region is None or region.owner!=owner:raise MemoryFault(0x1001,'Unowned range')
        if not region.readable or write and not region.writable:raise MemoryFault(0x1002,'Memory permission denied')
        return region

    def fill_plan(self,address,size,value):
        self.validate(address,size,write=True)
        if type(value) is not int or not 0<=value<=255:raise MemoryFault(0x1005,'Fill byte exceeds 8 bits')
        return (dict(address=address,bytes_hex=(bytes([value])*size).hex()),)

    def read(self,address,size):
        self.validate(address,size)
        if self.reader is None:raise MemoryFault(0x1004,'No immutable guest-memory snapshot')
        data=self.reader(address,size)
        if not isinstance(data,bytes) or len(data)!=size:raise MemoryFault(0x1004,'Incomplete guest-memory read')
        return data
