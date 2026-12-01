"""Read-only exFAT extents, boot checksums and directory sets; never mounts.

Trimmed free tails are reported, never synthesized. Every extracted byte must
have allocated, present cluster backing. Source: Microsoft's exFAT specification.
"""
from pathlib import Path
import struct
from .firmware import FirmwareFormatError,read_at


def rotate_checksum(data,bits,skip=()):
    value=0;mask=(1<<bits)-1
    for i,b in enumerate(data):
        if i not in skip:value=(((value>>1)|((value&1)<<(bits-1)))+b)&mask
    return value


class ExfatReader:
    def __init__(self,path):
        self.path=Path(path);self.size=self.path.stat().st_size
        with self.path.open('rb') as stream:h=read_at(stream,self.size,0,512)
        if h[3:11]!=b'EXFAT   ' or h[510:512]!=b'\x55\xaa' or any(h[11:64]):
            raise FirmwareFormatError('Invalid exFAT boot sector')
        self.sector=1<<h[108];self.unit=self.sector*(1<<h[109]);self.fats=h[110]
        volume=struct.unpack_from('<Q',h,72)[0]
        fat,fatlen,heap,self.count,self.root,serial=struct.unpack_from('<6I',h,80)
        revision,flags=struct.unpack_from('<HH',h,104)
        if not 9<=h[108]<=12 or h[108]+h[109]>25 or self.fats not in (1,2) or revision!=0x100:
            raise FirmwareFormatError('Unsupported exFAT geometry/revision')
        self.active=flags&1
        if self.active>=self.fats or fat<24 or fatlen*self.sector<(self.count+2)*4 or heap<fat+fatlen*self.fats:
            raise FirmwareFormatError('Invalid exFAT FAT geometry')
        if not self.count or heap*self.sector+self.count*self.unit>volume*self.sector or not 2<=self.root<self.count+2:
            raise FirmwareFormatError('Invalid exFAT cluster geometry')
        self.heap=heap*self.sector;self.fat=(fat+self.active*fatlen)*self.sector
        if self.fat+fatlen*self.sector>self.size:raise FirmwareFormatError('exFAT FAT missing from trimmed image')
        checks=[]
        with self.path.open('rb') as stream:
            for origin in (0,12*self.sector):
                boot=read_at(stream,self.size,origin,11*self.sector)
                expected=rotate_checksum(boot,32,(106,107,112))
                stored=read_at(stream,self.size,origin+11*self.sector,self.sector)
                if any(v[0]!=expected for v in struct.iter_unpack('<I',stored)):
                    raise FirmwareFormatError('exFAT boot checksum mismatch')
                checks.append(expected)
        self.metadata=dict(sector_bytes=self.sector,cluster_bytes=self.unit,cluster_count=self.count,
            active_fat=self.active,fats=self.fats,root_cluster=self.root,serial=serial,
            declared_volume_bytes=volume*self.sector,present_image_bytes=self.size,
            unrepresented_tail=[self.size,volume*self.sector] if self.size<volume*self.sector else None,
            main_and_backup_boot_checksums=checks,boot_checksums_verified=True,
            original_cpu_boot_contract=False)
        self.bitmap=None
        entries=self.directory_entries(self.cluster_chain(self.root))
        bitmaps=[e for e in entries if e[0]==0x81 and e[1]&1==self.active]
        if len(bitmaps)!=1:raise FirmwareFormatError('Missing/ambiguous active exFAT allocation bitmap')
        entry=bitmaps[0];first=struct.unpack_from('<I',entry,20)[0];length=struct.unpack_from('<Q',entry,24)[0]
        if length!=(self.count+7)//8:raise FirmwareFormatError('exFAT bitmap size mismatch')
        extents=self.extents(first,length,False,check_bitmap=False)
        self.bitmap=b''.join(self.read_extents(extents,length))
        allocated=[i+2 for i in range(self.count) if self.bitmap[i//8]>>(i%8)&1]
        missing=[c for c in allocated if self.cluster_offset(c)+self.unit>self.size]
        self.metadata.update(allocated_clusters=len(allocated),allocated_clusters_outside_image=missing,
            allocation_bitmap_present=True)
        if missing:raise FirmwareFormatError('Allocated exFAT clusters absent from trimmed image')

    def cluster_offset(self,cluster):
        if not 2<=cluster<self.count+2:raise FirmwareFormatError('exFAT cluster outside heap')
        return self.heap+(cluster-2)*self.unit

    def cluster_chain(self,first):
        seen=set();cluster=first
        with self.path.open('rb') as stream:
            while True:
                self.cluster_offset(cluster)
                if cluster in seen:raise FirmwareFormatError('Cyclic exFAT FAT chain')
                if len(seen)>self.count:raise FirmwareFormatError('Excessive exFAT chain')
                seen.add(cluster);yield cluster
                cluster=struct.unpack('<I',read_at(stream,self.size,self.fat+cluster*4,4))[0]
                if cluster>=0xfffffff8:return
                if cluster in (0,1,0xfffffff7):raise FirmwareFormatError('Broken exFAT FAT chain')

    def extents(self,first,length,contiguous,check_bitmap=True):
        if length==0:return []
        count=(length+self.unit-1)//self.unit
        if count>self.count:raise FirmwareFormatError('exFAT extent exceeds cluster heap')
        if contiguous:clusters=range(first,first+count)
        else:
            clusters=list(self.cluster_chain(first))
            if len(clusters)!=count:raise FirmwareFormatError('exFAT FAT chain length mismatch')
        result=[];left=length
        for cluster in clusters:
            offset=self.cluster_offset(cluster);n=min(self.unit,left)
            if offset+n>self.size:raise FirmwareFormatError('exFAT referenced bytes absent from image')
            if check_bitmap and self.bitmap is not None and not self.bitmap[(cluster-2)//8]>>((cluster-2)%8)&1:
                raise FirmwareFormatError('exFAT file references unallocated cluster')
            result.append(dict(cluster=cluster,offset=offset,bytes=n));left-=n
        return result

    def read_extents(self,extents,length):
        left=length
        with self.path.open('rb') as stream:
            for e in extents:
                size=min(e['bytes'],left);stream.seek(e['offset'])
                while size:
                    n=min(size,1<<20);data=stream.read(n)
                    if len(data)!=n:raise FirmwareFormatError('Short exFAT extent')
                    yield data;size-=n;left-=n
        if left:raise FirmwareFormatError('Short exFAT file data')

    def directory_entries(self,clusters):
        total=0
        with self.path.open('rb') as stream:
            for cluster in clusters:
                total+=self.unit
                if total>16<<20:raise FirmwareFormatError('exFAT directory size limit')
                offset=self.cluster_offset(cluster)
                data=read_at(stream,self.size,offset,self.unit)
                for at in range(0,self.unit,32):
                    e=data[at:at+32]
                    if e[0]==0:return
                    yield e

    def files(self):
        visited=set();claimed=set();names=set();result=[]
        def walk(first,length,contiguous,prefix,depth):
            if depth>32 or first in visited:raise FirmwareFormatError('Cyclic/deep exFAT directory')
            visited.add(first)
            clusters=list(self.cluster_chain(first)) if length is None else [e['cluster'] for e in self.extents(first,length,contiguous)]
            entries=iter(self.directory_entries(clusters))
            for primary in entries:
                if primary[0]!=0x85:continue
                secondaries=primary[1]
                if not 2<=secondaries<=18:raise FirmwareFormatError('Invalid exFAT secondary entry count')
                secondary=[]
                for _ in range(secondaries):
                    try:secondary.append(next(entries))
                    except StopIteration as exc:raise FirmwareFormatError('Truncated exFAT entry set') from exc
                data=primary+b''.join(secondary)
                if rotate_checksum(data,16,(2,3))!=struct.unpack_from('<H',primary,2)[0]:
                    raise FirmwareFormatError('exFAT directory entry checksum mismatch')
                stream=secondary[0]
                if stream[0]!=0xc0 or any(e[0]!=0xc1 for e in secondary[1:]):
                    raise FirmwareFormatError('Unsupported exFAT secondary entry layout')
                n=stream[3]
                if not 1<=n<=255 or len(secondary)-1!=(n+14)//15:raise FirmwareFormatError('Invalid exFAT filename length')
                name=b''.join(e[2:32] for e in secondary[1:])[:n*2].decode('utf-16le',errors='strict')
                # The caller applies host path restrictions as well.
                if '/' in name or '\\' in name or name in ('.','..') or '\x00' in name:
                    raise FirmwareFormatError('Unsafe exFAT filename')
                relative=prefix+'/'+name if prefix else name
                if relative.casefold() in names:raise FirmwareFormatError('Duplicate exFAT name')
                names.add(relative.casefold())
                first=struct.unpack_from('<I',stream,20)[0]
                valid=struct.unpack_from('<Q',stream,8)[0];size=struct.unpack_from('<Q',stream,24)[0]
                attributes=struct.unpack_from('<H',primary,4)[0];directory=bool(attributes&0x10)
                if valid>size:raise FirmwareFormatError('exFAT valid length exceeds data length')
                extents=self.extents(first,size,bool(stream[1]&2))
                used={e['cluster'] for e in extents}
                if used&claimed:raise FirmwareFormatError('Cross-linked exFAT file clusters')
                claimed.update(used)
                if directory:
                    walk(first,size,bool(stream[1]&2),relative,depth+1)
                else:
                    result.append(dict(name=relative,bytes=valid,declared_data_bytes=size,first_cluster=first,
                        extents=extents,attributes=attributes,entry_set_checksum_verified=True,
                        unavailable_uninitialized_tail_bytes=size-valid))
                    if len(result)>8192:raise FirmwareFormatError('exFAT file count limit')
        walk(self.root,None,False,'',0)
        self.metadata.update(files=len(result),all_file_entry_checksums_verified=True)
        return result
