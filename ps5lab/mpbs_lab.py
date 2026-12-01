"""Opt-in synthetic memory experiment. No assertion of a Sony MPBS contract."""
import copy
import hashlib
import struct

from .boot_ownership import disjoint_ranges
from .early_paging import PhysicalCapture, inventory
from .efi_guest_map import build_efi
from .efi_vm import validate_native_efi
from .globe_entry_probe import TABLES
from .globe_preload import record
from .globe_preload_probe import PreloadMemory
from .harness import write_json
from .paging_harness import PAGE, PagingLayout, diagnose
from .preload_metadata import parse_preload
from .x86_effects import Dependency
from .debugextn import interrupt_gate

FRONTIER = 0xffffffff808c483f
READ = 0xffff80000009b6c4
STATE = dict(cr0=0x80010033, cr3=TABLES, cr4=0x20, efer=0xd00)


def diagnostic_bytes(size):
    return bytes((0xa5 + 37 * n) & 255 for n in range(size))


def initialize(config):
    size = config['size']
    if not isinstance(size, int) or size <= 0 or size > 4 * PAGE or size % PAGE:
        raise ValueError('Lab size must be 1..4 complete pages')
    pattern = config['pattern']
    if pattern not in ('diagnostic', 'zero'):
        raise ValueError('Unknown deterministic initialization')
    raw = bytearray(diagnostic_bytes(size) if pattern == 'diagnostic' else bytes(size))
    spans = []
    for override in config.get('overrides', []):
        at, value = override['offset'], bytes.fromhex(override['bytes_hex'])
        if not value or not 0 <= at < at + len(value) <= size:
            raise ValueError('Field override exceeds owned allocation')
        spans.append(dict(start=at, end=at+len(value), role='field override'))
        raw[at:at+len(value)] = value
    disjoint_ranges(spans, size)
    return bytes(raw)


def map_lab(tables, mapping, plan, e820, config, *, physical_bits=40):
    """Reuse the paging harness builder; independently inventory all resulting leaves."""
    if config.get('enabled') is not True:
        return tables, mapping, None
    if config.get('classification') != 'synthetic-laboratory-only':
        raise ValueError('Explicit synthetic classification required')
    if config.get('executable', False) or config.get('user', False):
        raise ValueError('This laboratory admits supervisor NX data only')
    payload = initialize(config)
    pa, va, size = config['pa'], config['va'], config['size']
    reservation = dict(start=pa, end=pa+size, efi_type=2, role='Synthetic MPBS lab data; unauthenticated')
    disjoint_ranges([*plan['physical_reservations'], reservation])
    if pa+size > plan['ram_bytes']:
        raise ValueError('Allocation exceeds configured RAM')
    ram = [((r['base']+PAGE-1)&-PAGE, r['end']&-PAGE) for r in e820 if r['type']==1]
    arena = next(r for r in plan['physical_reservations'] if r['start']==TABLES and r['efi_type']==2)
    layout = PagingLayout(ram, TABLES, arena['end']-TABLES, physical_bits=physical_bits)
    if len(tables) > len(layout.tables):
        raise ValueError('Baseline tables exceed arena')
    layout.tables[:len(tables)] = tables
    layout.next_table = len(tables)
    layout.mappings = [(v, m['pa'], PAGE) for v,m in mapping.items()]
    layout.reserve('synthetic-data', pa, size, payload)
    writable = config.get('writable', False)
    for offset in range(0,size,PAGE):
        layout.map(va+offset, 'synthetic-data', offset=offset, writable=writable)
    result = bytes(layout.tables[:layout.next_table])
    expected = dict(mapping)
    for offset in range(0,size,PAGE):
        expected[va+offset] = dict(pa=pa+offset,writable=writable,executable=False,role=reservation['role'])
    capture = PhysicalCapture([(TABLES,result)])
    census = inventory(capture.read, STATE, physical_bits)
    actual = {r['va']:r for r in census['leaves']}
    if set(actual) != set(expected):
        raise ValueError('Independent inventory found unexpected virtual leaves')
    for v,m in expected.items():
        got = actual[v]
        if (got['pa'],got['size'],got['writable'],got['executable'],got['user']) != (m['pa'],PAGE,m['writable'],m['executable'],False):
            raise ValueError('Independent mapping/permission mismatch')
    proof = dict(config=copy.deepcopy(config),payload_hex=payload.hex(),payload_sha256=hashlib.sha256(payload).hexdigest(),
                 reservation=reservation,original_mapping_count=len(mapping),mapping_count=len(expected),
                 table_pages=len(census['table_pages']),table_sha256=hashlib.sha256(result).hexdigest(),
                 walk=diagnose([(TABLES,result)],STATE,physical_bits,READ,8),
                 boundaries={hex(a):diagnose([(TABLES,result)],STATE,physical_bits,a,1)['allowed']
                             for a in (va-1,va,va+size-1,va+size)},
                 baseline_mappings_unchanged=True,hardware_authenticated=False)
    return result,expected,proof


def prepare_lab(prepared, config, ram, output):
    if config.get('enabled') is not True:
        return prepared, None
    before,loader,tables,mapping,old,c,data = prepared
    h = copy.deepcopy(old)
    plan = h['plan']
    tables,mapping,proof = map_lab(tables,mapping,plan,ram['e820'],config)
    plan['physical_reservations'].append(proof['reservation'])
    efi,descriptors = build_efi(ram['e820'],plan['ram_bytes'],plan['physical_reservations'],allow_high_ram=plan.get('experimental_large_ram',False))
    validate_native_efi(efi)
    plan['efi_descriptors'] = descriptors
    rows,_ = parse_preload(open(h['preload_path'],'rb').read(),0,plan['preload_bytes'])
    payload = b''.join(record(r['tag'],efi if r['tag']==0x9004 else r['payload']) for r in rows if r['tag']) + bytes(8)
    if len(payload)>PAGE:
        raise ValueError('Experimental EFI reservation exceeds preload capacity')
    plan['preload_bytes'] = len(payload)
    plan['preload_sha256'] = hashlib.sha256(payload).hexdigest()
    plan['synthetic_regions'] = [config]
    output.mkdir(parents=True,exist_ok=True)
    preload = output/'lab-preload.bin'
    preload.write_bytes(payload+bytes(PAGE-len(payload)))
    h['preload_path'] = str(preload)
    h['scope'] = 'Explicitly authorized synthetic MPBS backing experiment; not authentic Sony memory or hardware'
    h['mpbs_laboratory'] = proof
    h['original_kernel_changed'] = False
    (output/'synthetic-data.bin').write_bytes(bytes.fromhex(proof['payload_hex']))
    proof['payload_path'] = str(output/'synthetic-data.bin')
    write_json(output/'manifest.json',proof)
    return (before,loader,tables,mapping,h,c,data),proof


class LabMemory(PreloadMemory):
    def __init__(self,c,data,words,plan,payload):
        self.synthetic = plan.get('synthetic_regions', [])
        super().__init__(c,data,words,plan,payload)
        for r in self.synthetic:
            self.write(r['va'],initialize(r),initial=True)

    def check(self,at,size,write=False):
        for r in self.synthetic:
            if 0<size<=r['size'] and r['va']<=at and at+size<=r['va']+r['size']:
                if write and not r.get('writable',False):
                    raise Dependency('synthetic-readonly-write',address=at,size=size)
                return
        super().check(at,size,write)


def observe_final_fault(remote,session,before,insn,dependency,system,memory,tables):
    """Attempt only the measured first unmapped pmap store, stopping at its native #PF entry."""
    if before['rip']!=0xffffffff80494174 or insn.mnemonic!='rep stosq':return {}
    result=diagnose([(TABLES,tables)],before,40,before['rdi'],8,access='write')
    if result['allowed']:return dict(next_memory_walk=result)
    fault=result['parts'][-1]['walk']
    if fault['status']!='not_present':return dict(next_memory_walk=result)
    address=system['idt_base']+14*16
    memory.check(address,16);descriptor=remote.memory(address,16)
    gate=interrupt_gate(descriptor,14,system['idt_limit'])
    target=gate['target'];original=memory.read(target,1)
    if remote.memory(target,1)!=original:raise ValueError('Original page-fault handler bytes differ')
    stack=(before['rsp']&~15)-48;memory.check(stack,48,True)
    baseline=remote.memory(stack,48)
    for at in (target,insn.address+insn.size):
        if remote.command(f'Z1,{at:x},1')!='OK':raise ValueError('Page-fault breakpoint refused')
    packet=remote.command('c');after=remote.architectural_registers()
    for at in (target,insn.address+insn.size):remote.command(f'z1,{at:x},1')
    raw=remote.memory(after['rsp'],48);error,rip,cs,flags,rsp,ss=struct.unpack('<6Q',raw)
    if (error,rip,cs,rsp,ss)!=(2,before['rip'],before['cs'],before['rsp'],before['ss']):
        raise ValueError('Unexpected native #PF frame')
    if flags!=before['eflags']|0x10000 or after['rip']!=target or after['rsp']!=stack or after['cr2']!=before['rdi']:
        raise ValueError('Unexpected native #PF entry state')
    for name,value in before.items():
        if name not in ('rip','rsp','eflags','cr2') and after[name]!=value:raise ValueError('Unexpected page-fault register effect: '+name)
    if after['eflags']!=before['eflags']&~(0x10000|0x100|0x200|0x4000|0x20000):raise ValueError('Unexpected #PF flags')
    return dict(stop_reason='native-page-fault-before-handler',final_registers=after,
                observer_dependency=dependency,
                dependency=dict(rip=before['rip'],reason='native-unmapped-write',address=before['rdi'],size=8,
                                attempted_zero_bytes=before['rcx']*8,exception_vector=14,error_code=2),
                native_page_fault=dict(before=before,after=after,gate=gate,gate_address=address,descriptor_hex=descriptor.hex(),
                    frame_hex=raw.hex(),frame_address=stack,stack_before_hex=baseline.hex(),stop_packet=packet,
                    error_code=error,cr2=after['cr2'],instruction_retired=False,handler_instructions_executed=0,
                    attempted_zero_bytes=before['rcx']*8,next_memory_walk=result),
                fault_writes=[dict(address=stack,bytes_hex=raw.hex())])
