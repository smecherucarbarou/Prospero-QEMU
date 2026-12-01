"""Read a serialized capture through explicit, evidence-labelled coordinates.

No zero padding, no execution, no inference of a cold-boot checkpoint. The
caller must establish the projection; successful reads prove neither the
capture's provenance nor its lifetime.
"""
from .early_paging import CaptureMissing


class CaptureProjection:
    def __init__(self,data,regions):
        self.data=memoryview(data);self.regions=sorted((dict(r) for r in regions),key=lambda x:x['physical'])
        for r in self.regions:
            if any(type(r[k]) is not int for k in ('physical','offset','size')):raise ValueError('Noninteger projection')
            if r['physical']<0 or r['offset']<0 or r['size']<=0 or r['offset']+r['size']>len(data):
                raise ValueError('Projection outside original bytes')
            if not r.get('evidence'):raise ValueError('Projection requires evidence')
        for a,b in zip(self.regions,self.regions[1:]):
            if a['physical']+a['size']>b['physical']:raise ValueError('Overlapping physical projection')
        file_regions=sorted(self.regions,key=lambda x:x['offset'])
        if any(a['offset']+a['size']>b['offset'] for a,b in zip(file_regions,file_regions[1:])):
            raise ValueError('Serialized bytes ambiguously reused')

    def offset(self,address,size):
        if type(size) is not int or size<=0 or type(address) is not int or address<0:raise ValueError('Invalid read extent')
        for r in self.regions:
            if r['physical']<=address and address+size<=r['physical']+r['size']:
                return r['offset']+address-r['physical']
        raise CaptureMissing(f'Physical range {address:#x}+{size:#x} is outside the observed projection')

    def read(self,address,size):
        offset=self.offset(address,size);return bytes(self.data[offset:offset+size])
