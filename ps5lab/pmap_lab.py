"""Default-off early-pmap translation experiments on explicitly owned guest RAM."""
import copy
import hashlib
from pathlib import Path
import struct

from .boot_ownership import disjoint_ranges
from .debugextn import interrupt_gate
from .early_paging import PhysicalCapture,inventory,canonical
from .globe_entry_probe import TABLES
from .globe_preload import map_ranges,CR3_ARENA_RESERVATION
from .harness import sha256,write_json
from .mpbs_lab import LabMemory,STATE
from .paging_harness import PAGE,diagnose
from .x86_effects import Dependency

REP_RIP=0xffffffff80494174
TARGET=0x14550000
TARGET_BYTES=0x2031000


def rep_interval(state,size=8,count=None):
    count=state['rcx'] if count is None else count
    if size not in (1,2,4,8) or not isinstance(count,int) or not 0<=count<=state['rcx']:
        raise ValueError('Invalid REP count/width')
    direction=-1 if state['eflags']&0x400 else 1
    first=state['rdi'];last=first+direction*size*(count-1) if count else first
    start=min(first,last);end=max(first,last)+size if count else first
    if not 0<=start<=end<=1<<64 or (count and (not canonical(start) or not canonical(end-1)
            or (start<0x800000000000 and end>0x800000000000))):
        raise ValueError('REP wraps or leaves canonical linear space')
    return dict(start=start,end=end,bytes=count*size,count=count,size=size,df=int(direction<0),
                next_rdi=(first+direction*size*count)&((1<<64)-1),
                pages=0 if count==0 else ((end+PAGE-1)//PAGE-start//PAGE))


def prepare_pmap(prepared,config,ram,output,*,emit=True):
    if config is None or config.get('enabled') is not True:return prepared,None
    if config.get('classification')!='synthetic-laboratory-only':raise ValueError('Synthetic label required')
    before,loader,tables,mapping,old,c,data=prepared
    h=copy.deepcopy(old);plan=h['plan'];regions=copy.deepcopy(config['regions'])
    if not regions:raise ValueError('No explicitly owned pmap mapping')
    owners=list(plan['physical_reservations'])
    arena_bytes=config.get('table_arena_bytes',0x40000)
    if not isinstance(arena_bytes,int) or arena_bytes%PAGE or not 0x40000<=arena_bytes<=0x100000:
        raise ValueError('Invalid opt-in table arena extension')
    if arena_bytes>0x40000:
        extension=dict(start=TABLES+0x40000,end=TABLES+arena_bytes,role='Explicit pmap lab table arena extension')
        if not any(x['type']==1 and x['base']<=extension['start'] and extension['end']<=x['end'] for x in ram['e820']):
            raise ValueError('Extended table arena is not usable RAM')
        owners.append(extension)
    ranges=[]
    for n,r in enumerate(regions):
        va,pa,size=r['va'],r['pa'],r['size']
        if any(not isinstance(v,int) or v%PAGE for v in (va,pa,size)) or not 0<size<=64<<20:
            raise ValueError('Invalid bounded pmap mapping geometry')
        if not 0<=pa<pa+size<=plan['ram_bytes']:raise ValueError('Backing exceeds configured RAM')
        if not any(x['type']==1 and x['base']<=pa and pa+size<=x['end'] for x in ram['e820']):
            raise ValueError('Pmap backing outside measured usable RAM')
        owners.append(dict(start=pa,end=pa+size,role=r['role']))
        ranges.append(dict(va=va,pa=pa,size=size,role=r['role']))
        if r.get('owner') not in ('observed-native-pmap-allocation','laboratory-separate-backing'):
            raise ValueError('Explicit native allocation or separate laboratory backing provenance required')
        if not 0<=r.get('initial_byte',0xa7)<=255:raise ValueError('Invalid diagnostic byte')
        r['name']=f'pmap-{n}'
    disjoint_ranges(owners)
    cr3_lab=config.get('native_cr3_kernel_map_lab')
    if cr3_lab and cr3_lab.get('tmr_continuation_pages') is True and (
            cr3_lab.get('enabled') is not True or cr3_lab.get('mode')!='continuity'):
        raise ValueError('TMR continuation pages require the enabled native CR3 continuity lab')
    if cr3_lab and cr3_lab.get('enabled') is True:
        if cr3_lab.get('mode') not in ('instruction-page','continuity'):
            raise ValueError('Unknown CR3 kernel mapping experiment')
        arena=dict(pa=0x260000,size=0x40000,va=None,owner='laboratory-separate-backing',
                   role='Private CR3 extension table arena; no initial virtual alias',initial_byte=0,name='cr3-arena')
        reserved=plan.get('native_cr3_arena_reservation')
        if reserved:
            if reserved!=CR3_ARENA_RESERVATION or reserved not in owners:
                raise ValueError('Native CR3 arena reservation contract differs')
            if (reserved['start'],reserved['end'])!=(arena['pa'],arena['pa']+arena['size']):
                raise ValueError('Reserved native CR3 arena geometry differs')
        else:disjoint_ranges([*owners,dict(start=arena['pa'],end=arena['pa']+arena['size'],role=arena['role'])])
        if not any(x['type']==1 and x['base']<=arena['pa'] and arena['pa']+arena['size']<=x['end'] for x in ram['e820']):
            raise ValueError('CR3 extension arena outside usable RAM')
        plan['native_cr3_kernel_map_lab']=copy.deepcopy(cr3_lab)
        plan['cr3_table_arena']=arena
    initial=tables
    tables,mapping=map_ranges(tables,mapping,ranges)
    if len(tables)>arena_bytes:raise ValueError('Pmap tables exceed explicitly reserved arena')
    census=inventory(PhysicalCapture([(TABLES,tables)]).read,STATE,40)
    actual={r['va']:r for r in census['leaves']}
    if set(actual)!=set(mapping):raise ValueError('Pmap leaf census mismatch')
    for va,m in mapping.items():
        got=actual[va]
        if (got['pa'],got['size'],got['writable'],got['executable'],got['user'])!=(m['pa'],PAGE,m['writable'],m['executable'],False):
            raise ValueError('Independent pmap translation/permission mismatch')
    if emit:output.mkdir(parents=True,exist_ok=True)
    if cr3_lab and cr3_lab.get('enabled') is True:regions.append(arena)
    for r in regions:
        path=output/(r['name']+'-initial.bin')
        payload=bytes([r.get('initial_byte',0xa7)])*r['size']
        if emit:path.write_bytes(payload)
        r['path']=str(path);r['sha256']=hashlib.sha256(payload).hexdigest()
    plan['pmap_regions']=regions
    proof=dict(schema='pmap-mapping-lab-v1',enabled=True,config=copy.deepcopy(config),regions=regions,
               baseline_tables_sha256=hashlib.sha256(initial).hexdigest(),tables_sha256=hashlib.sha256(tables).hexdigest(),
               mapping_count=len(mapping),table_pages=len(census['table_pages']),table_arena_bytes=arena_bytes,
               table_arena_extension=None if arena_bytes==0x40000 else extension,
               target_write=rep_interval(dict(rdi=TARGET,rcx=TARGET_BYTES//8,eflags=6)),
               target_walk=diagnose([(TABLES,tables)],STATE,40,TARGET,8,access='write'),
               efi_changed=False,ownership='Observed native allocation; candidate linear translation, not authentic Sony contract',
               hardware_authenticated=False)
    h['pmap_mapping_laboratory']=proof
    if emit:write_json(output/'pmap-manifest.json',proof)
    return (before,loader,tables,mapping,h,c,data),proof


class PmapMemory(LabMemory):
    def __init__(self,c,data,words,plan,payload):
        self.titania_compat=plan.get('titania_uart_compat',False)
        self.titania_config=0xffffffff
        self.titania_tx=[]
        self.mp4_words={}
        self.firmware_aliases=[]
        self.firmware_walk_cache={}
        self.pmap_regions=list(plan.get('pmap_regions',[]))
        self.buffers=[bytearray([r.get('initial_byte',0xa7)])*r['size'] for r in self.pmap_regions]
        super().__init__(c,data,words,plan,payload)

    def region(self,at,size):
        for alias in reversed(getattr(self,'firmware_aliases',[])):
            if 0<size and alias['va']<=at and at+size<=alias['va']+alias['size']:
                state=getattr(self,'native_access_state',None)
                if getattr(self,'active_cr3',False) and state:
                    from .native_cr3_lab import physical_regions
                    cache=getattr(self,'firmware_walk_cache',None)
                    if cache is None:self.firmware_walk_cache=cache={}
                    key=(alias['name'],*(state[k] for k in ('cr0','cr3','cr4','efer')),state.get('cs',0))
                    if key not in cache:
                        walk=diagnose(physical_regions(self),state,40,alias['va'],alias['size'],access='read',supervisor_only=True)
                        cache[key]=walk['allowed'] and all(p['walk']['physical_address']==alias['pa']+p['walk']['virtual_address']-alias['va'] for p in walk['parts'])
                    if not cache[key]:continue
                buffer=self.buffers[next(n for n,r in enumerate(self.pmap_regions) if r['name']==alias['physical_owner'])]
                return alias,buffer
        state=getattr(self,'native_access_state',None)
        firmware=[(r,b) for r,b in zip(self.pmap_regions,self.buffers) if r.get('owner')=='observed-native-firmware-read']
        if firmware and state and getattr(self,'active_cr3',False) and 0<size<=PAGE:
            from .native_cr3_lab import physical_regions
            walk=diagnose(physical_regions(self),state,40,at,size,access='read',supervisor_only=True)
            if walk['allowed']:
                pa=walk['parts'][0]['walk']['physical_address']
                if all(p['walk']['physical_address']==pa+p['walk']['virtual_address']-at for p in walk['parts']):
                    for owner,buffer in firmware:
                        if owner['pa']<=pa and pa+size<=owner['pa']+owner['size']:
                            return dict(owner,va=at,pa=pa,size=size),memoryview(buffer)[pa-owner['pa']:pa-owner['pa']+size]
        found=next(((r,b) for r,b in zip(self.pmap_regions,self.buffers) if r.get('owner')!='observed-native-firmware-read' and r['va'] is not None and 0<size and r['va']<=at and at+size<=r['va']+r['size']),None)
        if found:return found
        plan=getattr(self,'plan',{})
        if plan.get('experimental_large_ram') and plan.get('sony_tmr_hle_continue'):
            bases={r['va']-r['pa'] for r in self.pmap_regions if r['va'] is not None and r['va']>=0xffff800000000000 and r.get('owner')=='observed-native-pmap-allocation'}
            if len(bases)!=1:raise ValueError('Native DMAP aliases disagree')
            base=next(iter(bases));pa=at-base
            found=next(((dict(r,va=base+r['pa']),b) for r,b in zip(self.pmap_regions,self.buffers) if 0<size and r['pa']<=pa and pa+size<=r['pa']+r['size']),None)
            if found:return found
            state=getattr(self,'native_access_state',None)
            if state and getattr(self,'active_cr3',False) and 0<size<=4096 and at//4096==(at+size-1)//4096:
                # Sony's native recursive PML4 slot aliases existing table RAM.
                # Discover it from the current hierarchy; never add a mapping.
                from .native_cr3_lab import physical_regions
                root=state['cr3']&0x000ffffffffff000;entry_pa=root+((at>>39)&511)*8
                entry=next((int.from_bytes(b[entry_pa-r['pa']:entry_pa-r['pa']+8],'little')
                            for r,b in zip(self.pmap_regions,self.buffers) if r['pa']<=entry_pa and entry_pa+8<=r['pa']+r['size']),0)
                if entry&0x000ffffffffff000!=root:return None
                result=diagnose(physical_regions(self),state,40,at,size,access='read',supervisor_only=True)
                if result['allowed'] and len(result['parts'])==1:
                    walk=result['parts'][0]['walk'];root=state['cr3']&0x000ffffffffff000
                    if walk['steps'][0]['entry']&0x000ffffffffff000==root:
                        pa=walk['physical_address']
                        return next(((dict(r,va=at-(pa-r['pa'])),b) for r,b in zip(self.pmap_regions,self.buffers)
                                     if r['pa']<=pa and pa+size<=r['pa']+r['size']),None)
        return None

    def reconcile_table_alias(self,at,raw):
        found=self.region(at,len(raw))
        if found and found[0].get('readonly'):return None
        if not found or found[0]['va']==next(r['va'] for r,b in zip(self.pmap_regions,self.buffers) if b is found[1]):return None
        region,buffer=found;offset=at-region['va'];old=bytes(buffer[offset:offset+len(raw)])
        if old==raw:return None
        if at%8 or len(raw)%8:raise ValueError('Unaligned paging alias mutation')
        for n in range(0,len(raw),8):
            before=int.from_bytes(old[n:n+8],'little');after=int.from_bytes(raw[n:n+8],'little')
            mask=self.cr3_access_entries.get(region['pa']+offset+n,0)
            if before&~after or (before^after)&~mask:raise ValueError('Unexplained paging alias mutation')
        buffer[offset:offset+len(raw)]=raw
        return dict(address=at,before_hex=old.hex(),after_hex=raw.hex())

    def titania_offset(self,at,size):
        off=at-0xffffafe1c1010100
        return off if self.titania_compat and size==4 and off in (0,4,8,12) else None

    def mp4_offset(self,at,size):
        off=at-0xffffafe1e04f6000
        return off if getattr(self,'plan',{}).get('mp4_assist_mmio') and size==4 and off in (0,0x1000,0x2000,0x3000) else None

    def check(self,at,size,write=False):
        mp4=self.mp4_offset(at,size)
        if mp4 is not None:
            if not write and mp4 not in self.mp4_words:raise Dependency('mp4-unwritten-register-read',address=at)
            return
        off=self.titania_offset(at,size)
        if off is not None:
            if write and off not in (4,8):raise Dependency('titania-unsupported-register-write',address=at)
            if not write and off==4:raise Dependency('titania-write-only-register',address=at)
            return
        found=self.region(at,size)
        if found:
            if write and found[0].get('readonly'):raise Dependency('write-to-captured-firmware',address=at,size=size)
            return
        if (self.plan.get('native_elf_bulk_access') and 4096<size<=65536
                and any(s['flags']&2 and not s['flags']&1 and s['vaddr']<=at
                        and at+size<=s['vaddr']+s['memsz'] for s in self.loads)):
            # Preserve the existing ELF permissions, relocation checks and
            # byte model; only split a bounded access into admitted pages.
            end=at+size
            while at<end:
                count=min(end-at,PAGE-at%PAGE)
                super().check(at,count,write);at+=count
            return
        super().check(at,size,write)

    def read(self,at,size):
        mp4=self.mp4_offset(at,size)
        if mp4 is not None:
            self.check(at,size);return self.mp4_words[mp4]
        off=self.titania_offset(at,size)
        if off is not None:
            self.check(at,size)
            return (self.titania_config if off==8 else 0).to_bytes(4,'little')
        found=self.region(at,size)
        if found:
            r,b=found;return bytes(b[at-r['va']:at-r['va']+size])
        return super().read(at,size)

    def write(self,at,data,initial=False):
        mp4=self.mp4_offset(at,len(data))
        if mp4 is not None:
            self.mp4_words[mp4]=bytes(data);return
        off=self.titania_offset(at,len(data))
        if off is not None:
            self.check(at,len(data),write=True)
            if off==4:self.titania_tx.append(int.from_bytes(data,'little')&255)
            else:self.titania_config=int.from_bytes(data,'little')
            return
        found=self.region(at,len(data))
        if found:
            if found[0].get('readonly'):self.check(at,len(data),write=True)
            getattr(self,'firmware_walk_cache',{}).clear()
            r,b=found;b[at-r['va']:at-r['va']+len(data)]=data
        else:super().write(at,data,initial=initial)

    def fill(self,at,size,pattern):
        found=self.region(at,size)
        if not found:
            if not elf_bulk_owner(self,at,size):raise ValueError('Bulk write outside pmap owner')
            raw=pattern*(size//len(pattern));offset=0
            while offset<size:
                count=min(size-offset,PAGE-(at+offset)%PAGE)
                self.write(at+offset,raw[offset:offset+count]);offset+=count
            return
        if found[0].get('readonly'):self.check(at,size,write=True)
        getattr(self,'firmware_walk_cache',{}).clear()
        r,b=found;b[at-r['va']:at-r['va']+size]=pattern*(size//len(pattern))


def elf_bulk_owner(memory,at,size):
    """An existing original RW ELF extent, never a new allocation or mapping."""
    if not memory.plan.get('native_elf_bulk_access') or not 0<size<=64<<20:return None
    owners=[s for s in memory.plan['segment_mapping']['segments'] if 'W' in s['permissions']
            and 'X' not in s['permissions'] and s['link_vaddr']<=at
            and at+size<=s['link_vaddr']+s['memory_bytes']]
    if len(owners)!=1:return None
    s=owners[0]
    return dict(va=s['link_vaddr'],pa=s['staging_physical'],size=s['memory_bytes'],
                owner='original-elf-rw',segment=s['index'],readonly=False)


def read_bulk_model(memory,at,size):
    chunks=[];offset=0
    while offset<size:
        count=min(size-offset,PAGE-(at+offset)%PAGE)
        chunks.append(memory.read(at+offset,count));offset+=count
    return b''.join(chunks)


BIOS_MAP_CALLS={0xffffffff80a87bbb:(0x40e,2),0xffffffff80a87bf4:None,0xffffffff80a87cd1:(0xe0000,0x20000)}
BIOS_MAP_RETURNS={at+5:at for at in BIOS_MAP_CALLS}


def native_bios_spec(memory,call,returned,receipts):
    """Admit observed native firmware mappings; create no translation or RAM."""
    from .efi_vm import flatview,covered
    from .native_cr3_lab import physical_regions
    if not memory.plan.get('native_bios_reads'):raise ValueError('Native BIOS reads are disabled')
    site=call['rip'];pa=call['before']['rdi'];size=call['before']['rsi'];va=returned['rax']
    if site not in BIOS_MAP_CALLS or call['mnemonic']!='call' or call['after']['rip']!=0xffffffff80b81a00:
        raise ValueError('Unverified native BIOS map caller')
    if returned['rip']!=site+5 or returned['cs']&3 or not 0xffff800000000000<=va<va+size<1<<64:
        raise ValueError('Invalid native BIOS map return')
    expected=BIOS_MAP_CALLS[site]
    if expected is None:
        bda=next((r for r in receipts if r['region']['pa']==0x40e and r['region']['size']==2),None)
        if bda is None:raise ValueError('EBDA mapping lacks native BDA provenance')
        expected=(int.from_bytes(bytes.fromhex(bda['rsp_prefix_hex']),'little')<<4,0x400)
        if not 0x410<=expected[0] or expected[0]+expected[1]>0xa0000:raise ValueError('EBDA is outside bounded BIOS RAM')
    if (pa,size)!=expected:raise ValueError('Native BIOS request differs from original call contract')
    if not any(r['role']=='BIOS, Multiboot, low scalar page and laboratory stack' and r['start']<=pa
               and pa+size<=r['end'] for r in memory.plan['physical_reservations']):
        raise ValueError('BIOS request is not in the existing firmware reservation')
    profile=Path(memory.plan['ram_profile_directory'])/'ram-memory-tree.txt'
    source=profile.read_text();backing=[r for r in flatview(source) if r['kind'] in ('ram','rom') and r['name'].split()[0] in ('pc.ram','pc.bios')]
    if not covered(pa,pa+size,[(r['start'],r['end']) for r in backing]):raise ValueError('BIOS bytes lack measured QEMU backing')
    walks=[];offset=0
    while offset<size:
        at=va+offset;count=min(size-offset,PAGE-at%PAGE)
        walk=diagnose(physical_regions(memory),returned,40,at,count,access='read',supervisor_only=True)
        leaf=walk['parts'][0]['walk']
        if not walk['allowed'] or leaf['physical_address']!=pa+offset or not leaf['effective_nx']:
            raise ValueError('Native BIOS translation differs from requested physical backing')
        walks.append(walk);offset+=count
    region=dict(name=f'native-bios-{len(receipts)}',va=va,pa=pa,size=size,readonly=True,
                owner='observed-native-firmware-read',role='Existing QEMU BIOS data, read-only observation')
    return dict(region=region,walks=walks,call_rip=site,memory_tree_sha256=hashlib.sha256(source.encode()).hexdigest(),
                backing=[r for r in backing if r['start']<pa+size and pa<r['end']])


def install_bios_alias(memory,spec,raw):
    region=spec['region'];pa=region['pa'];size=region['size']
    if len(raw)!=size:raise ValueError('Incomplete BIOS snapshot')
    found=next(((r,b) for r,b in zip(memory.pmap_regions,memory.buffers) if r['pa']==pa and r['size']==size),None)
    if found:
        owner,buffer=found
        if not owner.get('readonly') or bytes(buffer)!=raw:raise ValueError('Existing firmware backing differs')
    else:
        if any(r['pa']<pa+size and pa<r['pa']+r['size'] for r in memory.pmap_regions):raise ValueError('Firmware snapshot overlaps another physical owner')
        owner=region;memory.pmap_regions.append(owner);memory.buffers.append(bytearray(raw))
    memory.firmware_aliases.append(dict(region,physical_owner=owner['name']))


def adopt_native_bios(remote,session,run,memory,call,returned,receipts):
    spec=native_bios_spec(memory,call,returned,receipts);region=spec['region'];path=run/(region['name']+'-initial.bin')
    session.qmp('pmemsave',dict(val=region['pa'],size=region['size'],filename=str(path)))
    raw=path.read_bytes();prefix=remote.memory(region['va'],min(region['size'],16))
    if len(raw)!=region['size'] or raw[:len(prefix)]!=prefix:raise ValueError('Native BIOS physical/virtual bytes differ')
    install_bios_alias(memory,spec,raw)
    return dict(**spec,path=str(path),sha256=hashlib.sha256(raw).hexdigest(),rsp_prefix_hex=prefix.hex(),
                allocation_created_by_host=False,mapping_added=False,initialization_supplied=False)


def native_acpi_spec(memory,step,ram,tree):
    """Observe the reserved RAM pool reached by Sony's actual RSDP read."""
    from .efi_vm import flatview
    if not memory.plan.get('native_acpi_reads'):raise ValueError('Native ACPI reads are disabled')
    if (step['rip']!=0xffffffff80a9b20c or step['bytes_hex']!='418b7f10'
            or not step['retired'] or step['after']['rip']!=0xffffffff80a9b210):
        raise ValueError('Unverified native RSDT pointer read')
    rsdp_va=step['before']['r15'];rsdp=memory.read(rsdp_va,20)
    owner=memory.region(rsdp_va,20)
    if not owner or owner[0].get('owner')!='observed-native-firmware-read' or not owner[0].get('readonly'):
        raise ValueError('RSDP lacks captured firmware ownership')
    root=int.from_bytes(rsdp[16:20],'little')
    if (rsdp[:8]!=b'RSD PTR ' or sum(rsdp)%256 or rsdp[15]!=0
            or step['after']['rdi']!=root
            or step['reads']!=[dict(address=rsdp_va+16,bytes_hex=rsdp[16:20].hex())]):
        raise ValueError('Native RSDT pointer lacks valid captured RSDP provenance')
    pools=[r for r in ram['e820'] if r['type'] in (2,3,4) and r['base']<=root<r['end']]
    if len(pools)!=1:raise ValueError('ACPI root lacks a unique reserved E820 pool')
    pool=pools[0];pa=pool['base'];size=pool['end']-pa
    if not 0<size<=0x20000 or pa%PAGE or size%PAGE or pool['end']>1<<32:
        raise ValueError('ACPI reserved pool exceeds bounded observation')
    backing=[r for r in flatview(tree) if r['start']<=pa and pool['end']<=r['end']
             and r['kind']=='ram' and r['name'].split()[0]=='pc.ram']
    if len(backing)!=1:raise ValueError('ACPI pool lacks live pc.ram backing')
    profile=(Path(memory.plan['ram_profile_directory'])/'ram-memory-tree.txt').read_text()
    if backing[0] not in flatview(profile):raise ValueError('Live ACPI backing differs from measured profile')
    region=dict(name='native-acpi-pool',va=None,pa=pa,size=size,readonly=True,
                owner='observed-native-firmware-read',role='Existing reserved QEMU ACPI RAM, read-only observation')
    return dict(region=region,e820=pool,backing=backing[0],rsdp_va=rsdp_va,rsdp_hex=rsdp.hex(),
                root_pa=root,memory_tree_sha256=hashlib.sha256(tree.encode()).hexdigest())


def install_acpi_pool(memory,spec,raw):
    region=spec['region'];pa=region['pa'];size=region['size']
    if len(raw)!=size:raise ValueError('Incomplete ACPI snapshot')
    if any(r['pa']<pa+size and pa<r['pa']+r['size'] for r in memory.pmap_regions):
        raise ValueError('ACPI snapshot overlaps another physical owner')
    if any(r['start']<pa+size and pa<r['end'] for r in memory.plan['physical_reservations']):
        raise ValueError('ACPI snapshot overlaps a physical reservation')
    memory.pmap_regions.append(region);memory.buffers.append(bytearray(raw))


def adopt_native_acpi(remote,session,run,memory,step,ram):
    tree=session.qmp('human-monitor-command',{'command-line':'info mtree -f'})
    tree_event_index=len(session.events)-1
    spec=native_acpi_spec(memory,step,ram,tree);region=spec['region']
    tree_path=run/'native-acpi-memory-tree.txt';tree_path.write_bytes(tree.encode('utf-8'))
    (run/'native-acpi-memory-regions.txt').write_bytes(
        session.qmp('human-monitor-command',{'command-line':'info mtree'}).encode('utf-8'))
    path=run/'native-acpi-pool-initial.bin';readback=run/'native-acpi-pool-readback.bin'
    for target in (path,readback):
        session.qmp('pmemsave',dict(val=region['pa'],size=region['size'],filename=str(target)))
    raw=path.read_bytes()
    if raw!=readback.read_bytes():raise ValueError('ACPI stopped-CPU snapshots differ')
    rsdp=remote.memory(spec['rsdp_va'],20)
    if rsdp.hex()!=spec['rsdp_hex']:raise ValueError('RSDP live virtual readback differs')
    install_acpi_pool(memory,spec,raw)
    return dict(**spec,path=str(path),sha256=hashlib.sha256(raw).hexdigest(),
                readback_path=str(readback),tree_path=str(tree_path),
                tree_event_index=tree_event_index,
                allocation_created_by_host=False,mapping_added=False,initialization_supplied=False)


VM_BOOT_MAPS={0xffffffff80d3442d:(0xffffffff80d343ba,'rbx','r15','rbx'),
              0xffffffff80d344d9:(0xffffffff80d344a5,'r13','rbx','r13'),
              0xffffffff80d345f5:(0xffffffff80d345b7,'rbx','rax','rbx'),
              0xffffffff8076bf5a:(0xffffffff8076bf4f,'rbx','rcx','rbx')}
VM_BOOT_RETURNS={at+5:at for at in VM_BOOT_MAPS}
PHYS_AVAIL=0xffffffff844807f0


def vm_boot_return_site(plan,rip,adopted_count=0):
    version=plan.get('native_vm_boot_contract_version',1)
    if version not in (1,2):raise ValueError('Unsupported native VM boot contract version')
    site=VM_BOOT_RETURNS.get(rip)
    if site==0xffffffff8076bf5a and (version!=2 or adopted_count!=3):return None
    return site


def native_vm_boot_spec(memory,call,returned,steps,ram,tree,receipts):
    """Observe Sony's pending boot carve, before its native initialization."""
    from .efi_vm import flatview
    from .native_cr3_lab import physical_regions
    if not memory.plan.get('native_vm_boot_owner'):raise ValueError('Native VM boot ownership is disabled')
    site=call['rip']
    if (vm_boot_return_site(memory.plan,site+5,len(receipts))!=site or not call['retired'] or call['mnemonic']!='call'
            or call['after']['rip']!=0xffffffff80aa62f0 or returned['rip']!=site+5 or returned['cs']&3):
        raise ValueError('Unverified native VM boot map return')
    sub,high,amount,destination=VM_BOOT_MAPS[site]
    carve=next((s for s in reversed(steps) if s['rip']==sub and s.get('retired')),None)
    if carve is None or carve['mnemonic']!='sub':raise ValueError('Native VM boot subtraction is missing')
    end=carve['before'][high];requested=carve['before'][amount]
    pa=carve['after'][destination]&-0x4000;size=end-pa;va=returned['rax']
    if (not 0<requested<=size<=64<<20 or size-requested>=0x4000
            or carve['after'][destination]!=end-requested or (pa|end)%0x4000
            or (call['before']['rsi'],call['before']['rdx'])!=(pa,end)):
        raise ValueError('Native VM boot carve geometry differs')
    raw=memory.read(PHYS_AVAIL,0x200);ranges=[]
    for offset in range(0,len(raw),16):
        lo,hi=struct.unpack_from('<QQ',raw,offset)
        if (lo,hi)==(0,0):break
        if not 0<lo<hi<1<<40:raise ValueError('Invalid native phys_avail range')
        ranges.append((lo,hi))
    else:raise ValueError('Native phys_avail lacks a bounded terminator')
    if not ranges:raise ValueError('Native phys_avail is empty')
    ordered=sorted(ranges)
    if any(a[1]>b[0] for a,b in zip(ordered,ordered[1:])):raise ValueError('Native free ranges overlap')
    index,(lo,hi)=max(enumerate(ranges),key=lambda row:row[1][1]-row[1][0])
    cursor=hi if not receipts else receipts[-1]['region']['pa']
    if (not lo<=pa<end<=hi or end!=cursor or any(r['free_range']!=[lo,hi] for r in receipts)):
        raise ValueError('Native VM selection is not the descending largest free range')
    bases={r['va']-r['pa'] for r in memory.pmap_regions if r.get('owner')=='observed-native-pmap-allocation'
           and r['va'] is not None and r['va']>=0xffff800000000000}
    if len(bases)!=1 or va-pa!=next(iter(bases)) or not 0xffff800000000000<=va<va+size<1<<64:
        raise ValueError('Native VM boot pointer differs from measured DMAP')
    if not any(r['type']==1 and r['base']<=pa and end<=r['end'] for r in ram['e820']):
        raise ValueError('Native VM boot storage lacks measured usable RAM')
    if (any(r['pa']<end and pa<r['pa']+r['size'] for r in memory.pmap_regions)
            or any(r['start']<end and pa<r['end'] for r in memory.plan['physical_reservations'])):
        raise ValueError('Native VM boot selection overlaps an existing owner or reservation')
    backing=[r for r in flatview(tree) if r['kind']=='ram' and r['name'].split()[0]=='pc.ram'
             and r['start']<=pa and end<=r['end']]
    if len(backing)!=1:raise ValueError('Native VM boot selection lacks live pc.ram backing')
    profile=(Path(memory.plan['ram_profile_directory'])/'ram-memory-tree.txt').read_text()
    if backing[0] not in flatview(profile):raise ValueError('Live VM boot backing differs from profile')
    physical=physical_regions(memory)
    census=inventory(PhysicalCapture(physical).read,dict(returned,cr4=returned['cr4']&~((1<<20)|(1<<21))),40)
    if any(pa<p+PAGE and p<end for p in census['table_pages']):raise ValueError('VM boot selection contains an active table')
    walks=[]
    for offset in range(0,size,PAGE):
        walk=diagnose(physical,returned,40,va+offset,min(PAGE,size-offset),access='write',supervisor_only=True)
        if not walk['allowed']:raise ValueError('Native VM boot page is not writable')
        for part in walk['parts']:
            w=part['walk']
            if w['physical_address']!=pa+w['virtual_address']-va or not w['effective_nx']:
                raise ValueError('Native VM boot page differs from selected physical backing')
        walks.append(walk)
    region=dict(name=f'native-vm-boot-{len(receipts)}',va=va,pa=pa,size=size,
        owner='observed-native-vm-boot-selection',readonly=False,
        role='Original Sony pending boot selection from phys_avail; existing RAM')
    return dict(region=region,call_rip=site,carve_rip=sub,requested_size=requested,free_range=[lo,hi],
        free_slot_upper=PHYS_AVAIL+index*16+8,phys_avail_hex=raw.hex(),backing=backing[0],walks=walks,
        active_table_pages=census['table_pages'],memory_tree_sha256=hashlib.sha256(tree.encode()).hexdigest(),
        native_free_cursor_commit_observed=False)


def install_vm_boot(memory,spec,raw):
    region=spec['region'];pa=region['pa'];end=pa+region['size']
    if len(raw)!=region['size']:raise ValueError('Incomplete native VM boot snapshot')
    if any(r['pa']<end and pa<r['pa']+r['size'] for r in memory.pmap_regions):
        raise ValueError('Native VM boot snapshot overlaps a physical owner')
    memory.pmap_regions.append(region);memory.buffers.append(bytearray(raw))


def adopt_native_vm_boot(remote,session,run,memory,call,returned,steps,ram,receipts):
    tree=session.qmp('human-monitor-command',{'command-line':'info mtree -f'});tree_index=len(session.events)-1
    spec=native_vm_boot_spec(memory,call,returned,steps,ram,tree,receipts);r=spec['region']
    tree_path=run/(r['name']+'-tree.txt');tree_path.write_bytes(tree.encode())
    path=run/(r['name']+'-initial.bin');readback=run/(r['name']+'-readback.bin')
    for target in (path,readback):session.qmp('pmemsave',dict(val=r['pa'],size=r['size'],filename=str(target)))
    raw=path.read_bytes();prefix=remote.memory(r['va'],min(32,r['size']))
    free=remote.memory(PHYS_AVAIL,0x200)
    if raw!=readback.read_bytes() or raw[:len(prefix)]!=prefix or free.hex()!=spec['phys_avail_hex']:
        raise ValueError('Native VM boot snapshot or virtual readback differs')
    install_vm_boot(memory,spec,raw)
    return dict(**spec,path=str(path),readback_path=str(readback),sha256=hashlib.sha256(raw).hexdigest(),
        tree_path=str(tree_path),tree_event_index=tree_index,rsp_prefix_hex=prefix.hex(),
        allocation_created_by_host=False,mapping_added=False,initialization_supplied=False)


def native_msgbuf_spec(memory,steps,ram,application):
    """Admit the exact native high-end carve; create no allocation or mapping."""
    if not memory.plan.get('native_msgbuf_owner'):raise ValueError('Native msgbuf ownership is not enabled')
    carve=next(s for s in reversed(steps) if s['rip']==0xffffffff80bcaaad)
    pointer=steps[-1]
    if pointer['rip']!=0xffffffff80bcaad8 or not pointer['retired'] or not carve['retired']:
        raise ValueError('Native message-buffer carve is not retired')
    pa=carve['before']['rax'];va=pointer['before']['rsi']
    end=int.from_bytes(bytes.fromhex(carve['writes_before'][0]['bytes_hex']),'little');size=end-pa
    requested=int.from_bytes(memory.read(0xffffffff841c2bf0,4),'little')
    if size!=((requested+0x3fff)&-0x4000) or not 0<size<=0x100000 or (pa|size)&0x3fff:
        raise ValueError('Native message-buffer allocation geometry differs')
    if carve['writes_after']!=[dict(address=carve['before']['rsi'],bytes_hex=pa.to_bytes(8,'little').hex())]:
        raise ValueError('Native free interval was not shortened by the carve')
    if pointer['writes_after']!=[dict(address=0xffffffff844806d0,bytes_hex=va.to_bytes(8,'little').hex())]:
        raise ValueError('Native message-buffer global differs')
    bases={r['va']-r['pa'] for r in memory.pmap_regions if r['va'] is not None and r.get('owner')=='observed-native-pmap-allocation' and r['va']>=0xffff800000000000}
    if len(bases)!=1 or va-pa!=next(iter(bases)):raise ValueError('Native msgbuf does not use the measured DMAP')
    if not any(x['type']==1 and x['base']<=pa and end<=x['end'] for x in ram['e820']):
        raise ValueError('Native message buffer is not physically backed by usable RAM')
    owners=[(r['pa'],r['pa']+r['size']) for r in memory.pmap_regions]
    owners += [(r['start'],r['end']) for r in memory.plan['physical_reservations']]
    if not application or not application['backed']:raise ValueError('Application allocation provenance missing')
    owners.append((application['address'],application['address']+application['length']))
    if any(a<end and pa<b for a,b in owners):raise ValueError('Native message buffer overlaps existing ownership')
    from .native_cr3_lab import physical_regions
    walks=[]
    for offset in range(0,size,PAGE):
        result=diagnose(physical_regions(memory),pointer['after'],40,va+offset,PAGE,access='write',supervisor_only=True)
        w=result['parts'][0]['walk']
        if not result['allowed'] or w['physical_address']!=pa+offset or not w['effective_nx']:
            raise ValueError('Native msgbuf translation/backing/permissions disagree')
        walks.append(result)
    return dict(name='native-msgbuf',va=va,pa=pa,size=size,owner='observed-native-msgbuf-allocation',
                role='Original Sony high-end physical interval carve',requested_size=requested,walks=walks)


def adopt_native_msgbuf(remote,session,run,memory,steps,ram,application):
    spec=native_msgbuf_spec(memory,steps,ram,application);path=run/'native-msgbuf-initial.bin'
    session.qmp('pmemsave',dict(val=spec['pa'],size=spec['size'],filename=str(path)))
    raw=path.read_bytes()
    if len(raw)!=spec['size'] or remote.memory(spec['va']+spec['size']-0x48,0x48)!=raw[-0x48:]:
        raise ValueError('Native msgbuf physical/virtual preimage differs')
    memory.pmap_regions.append(spec);memory.buffers.append(bytearray(raw))
    return dict(region=spec,path=str(path),sha256=hashlib.sha256(raw).hexdigest(),
                allocation_created_by_host=False,mapping_added=False,initialization_supplied=False)


def observe_rep(remote,session,run,before,insn,system,memory,tables):
    """Execute one original REP using native completion/fault breakpoints and physical snapshots."""
    if insn.mnemonic!='rep stosq' or before['rcx']*8<=65536:return None
    found=memory.region(before['rdi'],8)
    span=rep_interval(before)
    original=elf_bulk_owner(memory,span['start'],span['bytes'])
    if original:
        if not getattr(memory,'active_cr3',False):raise Dependency('original-elf-rep-requires-native-cr3')
        if before['cs']&3 or before['eflags']&0x10300:raise Dependency('original-elf-rep-unsafe-context')
        r=original
    elif found:r,buffer=found
    else:return None
    if r.get('owner')=='observed-native-vm-boot-selection' and (before['cs']&3 or before['eflags']&0x10300):
        raise Dependency('native-vm-boot-rep-unsafe-context')
    if span['df']:raise Dependency('pmap-observer-forward-only',address=before['rdi'])
    writable=min(span['bytes'],r['va']+r['size']-span['start'])
    iterations=writable//8
    if not iterations:raise ValueError('No complete owned REP iteration')
    expected_rdi=before['rdi']+iterations*8
    active=getattr(memory,'active_cr3',False)
    if active and iterations<before['rcx']:raise Dependency('native-rep-outside-owned-region')
    regions=[(TABLES,tables)];native_walks=[]
    if active:
        from .native_cr3_lab import physical_regions,record_access
        regions=physical_regions(memory)
        fetch=diagnose(regions,before,40,insn.address,insn.size,access='execute',supervisor_only=True)
        if not fetch['allowed']:raise ValueError('Native REP code mapping is invalid')
        native_walks.append(dict(access='execute',walk=fetch))
    # Inspect every page rather than just the endpoints.
    for at in range(span['start'],span['start']+iterations*8,PAGE):
        got=diagnose(regions,before,40,at,min(PAGE,expected_rdi-at),access='write',supervisor_only=active)
        if not got['allowed']:raise ValueError('Owned REP page is not writable')
        if active:
            for part in got['parts']:
                w=part['walk']
                if w['physical_address']!=r['pa']+w['virtual_address']-r['va']:raise ValueError('Native REP alias backing differs')
            native_walks.append(dict(access='write',walk=got))
    if iterations<before['rcx'] and diagnose(regions,before,40,expected_rdi,8,access='write')['allowed']:
        raise ValueError('REP could escape the bounded owned region')
    sequence=len(list(run.glob('pmap-rep-*-before.bin')))
    stem=f'pmap-rep-{sequence:02d}'
    size=iterations*8;pa=r['pa']+before['rdi']-r['va']
    before_file=run/(stem+'-before.bin');after_file=run/(stem+'-after.bin')
    session.qmp('pmemsave',{'val':pa,'size':size,'filename':str(before_file)})
    if sha256(before_file)!=hashlib.sha256(read_bulk_model(memory,before['rdi'],size) if original else memory.read(before['rdi'],size)).hexdigest():raise ValueError('REP preimage differs from model')
    gate_at=system['idt_base']+14*16;descriptor=remote.memory(gate_at,16)
    gate=interrupt_gate(descriptor,14,system['idt_limit']);stack=(before['rsp']&~15)-48
    stack_before=remote.memory(stack,48)
    for at in (gate['target'],insn.address+insn.size):
        if remote.command(f'Z1,{at:x},1')!='OK':raise ValueError('REP endpoint breakpoint refused')
    stopped=remote.command('c');after=remote.architectural_registers()
    for at in (gate['target'],insn.address+insn.size):remote.command(f'z1,{at:x},1')
    complete=iterations==before['rcx']
    if not stopped.startswith(('T05','S05')) or after['rdi']!=expected_rdi or after['rcx']!=before['rcx']-iterations:
        raise ValueError('Native REP iteration count/registers differ')
    if after['rip']!=(insn.address+insn.size if complete else gate['target']):raise ValueError('Wrong REP completion/fault endpoint')
    pattern=(before['rax']&((1<<64)-1)).to_bytes(8,'little')
    session.qmp('pmemsave',{'val':pa,'size':size,'filename':str(after_file)})
    expected_hash=hashlib.sha256(pattern*iterations).hexdigest()
    if sha256(after_file)!=expected_hash:raise ValueError('Actual REP stores differ from repeated RAX')
    event=dict(rip=insn.address,bytes_hex=insn.bytes.hex(),mnemonic=insn.mnemonic,operands=insn.op_str,
               before=before,after=after,reads=[],writes_before=[],writes_after=[],mode='owned-rep-qmp-snapshot',
               retired=complete,rep_iterations=iterations,flags_mask=-1,bulk_write=dict(address=before['rdi'],physical=pa,size=size,pattern_hex=pattern.hex()),
               snapshots=dict(before=str(before_file),after=str(after_file),before_sha256=sha256(before_file),after_sha256=expected_hash),
               intended_interval=span,stop_packet=stopped)
    if original:event['original_elf_owner']=original
    if active:
        event['native_cr3_walks']=native_walks
        for row in native_walks:record_access(memory,row['walk'],row['access'])
    fault_writes=[]
    for name,value in before.items():
        if name not in ('rip','rdi','rcx','rsp','eflags','cr2') and after[name]!=value:raise ValueError('Unexpected REP register: '+name)
    if complete:
        if after['rsp']!=before['rsp'] or after['cr2']!=before['cr2'] or after['eflags']!=before['eflags']&~0x10000:
            raise ValueError('Unexpected completed REP control state')
    else:
        raw=remote.memory(stack,48);error,rip,cs,flags,rsp,ss=struct.unpack('<6Q',raw)
        if (error,rip,cs,flags,rsp,ss)!=(2,before['rip'],before['cs'],before['eflags']|0x10000,before['rsp'],before['ss']):
            raise ValueError('Partial REP #PF frame differs')
        if after['cr2']!=expected_rdi or after['rsp']!=stack:raise ValueError('Partial REP #PF address/stack differs')
        if after['eflags']!=before['eflags']&~(0x10000|0x100|0x200|0x4000|0x20000):raise ValueError('Unexpected partial REP handler flags')
        event['fault']=dict(gate=gate,gate_address=gate_at,descriptor_hex=descriptor.hex(),frame_address=stack,
                            frame_hex=raw.hex(),stack_before_hex=stack_before.hex(),cr2=after['cr2'],error_code=error,
                            handler_instructions_executed=0)
        fault_writes=[dict(address=stack,bytes_hex=raw.hex())]
    memory.fill(before['rdi'],size,pattern)
    return dict(item=event,state=after,stop=not complete,fault_writes=fault_writes)
