"""Reproducible Prospero laboratory boot inputs for the 07.00 kernel ELF.

This is a laboratory handoff, not the console's boot chain.  Every value is
either read from the original ELF, taken from the measured RAM profile, or
an explicit, named laboratory choice (see LAB_CHOICES).

Placement follows the relationship the kernel itself uses (its pmap maps
KERNBASE + physical) and the authentic console preload record recovered from
kdata: physical = virtual - KERNBASE, environment and module pages directly
after the image, kernend after them.  The image runs at its link address
(slide 0); RELATIVE relocations inside the declared image are applied with
bias 0, which is the identity for the 49,290 targets that already hold their
addend and fills the 2,952 targets the file leaves zero.
"""
import hashlib
import json
import struct
from pathlib import Path

KERNBASE = 0xffffffff80000000
PAGE = 0x1000
SUPPORTED_KERNEL_SHA256 = '8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e'
LOADER_LOAD = 0x100000
TABLES = 0x72000            # inside the console's reserved 0x70000-0xa0000 window
STACK_TOP = 0x70fe0         # loader stack used by every previous experiment
LOW_PAGE = 0x9b000          # boot parameter page (MPBS) read by the kernel
LOW_FIELDS = dict(window_word=0x9bf4c, placement_component=0x9bf54, physical_delta=0x9b6f4)
MPBS_SELECTOR_OFFSET = 0x360
# Direct-map slot.  pmap bootstrap (80aa3480) picks PML4/PDPT indices for
# its direct map from a DRBG seeded with the 4-byte value at 8193715c
# (zero in this ELF) and stores them at 84418be4/84418be8; it then clears
# new page-table pages through that direct map before switching CR3, so the
# loader must already map it.  The value below is what this image selects
# with seed 0: observed as the fault address of the first such access
# (0xffffafe1_06721000) and as the direct-map base in every earlier capture.
# The launcher re-reads 84418be4/8 after each run and reports a mismatch.
DMAP_SLOT = (0x15f, 0x184)
DMAP_GLOBALS = 0xffffffff84418be4
# Kernel constants used to size loader allocations (firmware specific).
STACK_PAGES_VA = 0xffffffff820c8598
DPCPU_LEA = (0xffffffff806e48c3, 0xffffffff806e48ca)

LAB_CHOICES = {
    'mpbs_selector': 'Byte at boot page +0x360; the kernel masks 0x60 and accepts 0x20 or 0x40. '
                     'Meaning unknown; 0x20 is the value every earlier continuation used.',
    'placement_components': 'window_word, placement_component and physical_delta are 0: no slide.',
    'environment': 'Empty kernel environment (the console environment was not recovered).',
    'relocations': 'In-image R_X86_64_RELATIVE applied with bias 0; targets beyond the declared '
                   'PT_LOAD memsz are not written (the console places environment/metadata there).',
    'dmap_slot': 'Loader maps the direct map at 0xffff800000000000 (read before pmap) and at PML4 0x15f / PDPT 0x184, the slot this image derives '
                 'from its zero DRBG seed (measured, not computed by the generator).',
    'firmware': 'SeaBIOS and QEMU i440FX ACPI tables, not PS5 firmware.',
}


class HandoffError(ValueError):
    pass


def _elf(data):
    if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        raise HandoffError('Not a little-endian ELF64 file')
    entry, phoff = struct.unpack_from('<QQ', data, 24)
    phentsize, phnum = struct.unpack_from('<HH', data, 54)
    phdrs = []
    for i in range(phnum):
        t, flags, off, va, pa, filesz, memsz, align = struct.unpack_from('<IIQQQQQQ', data, phoff + i * phentsize)
        phdrs.append(dict(index=i, type=t, flags=flags, offset=off, vaddr=va, paddr=pa,
                          filesz=filesz, memsz=memsz))
    return entry, phdrs


def _file_offset(loads, va, size):
    for s in loads:
        if s['vaddr'] <= va and va + size <= s['vaddr'] + s['filesz']:
            return s['offset'] + va - s['vaddr']
    raise HandoffError('Address %#x not file-backed' % va)


def _relocations(data, loads, phdrs):
    dyn = next(p for p in phdrs if p['type'] == 2)
    tags = {}
    for at in range(dyn['offset'], dyn['offset'] + dyn['filesz'], 16):
        tag, value = struct.unpack_from('<qQ', data, at)
        if tag == 0:
            break
        tags[tag] = value
    rela, size, ent = tags.get(7), tags.get(8), tags.get(9, 24)
    if rela is None or not size or ent != 24:
        raise HandoffError('No RELA table in PT_DYNAMIC')
    base = _file_offset(loads, rela, size)
    out = []
    for at in range(base, base + size, 24):
        target, info, addend = struct.unpack_from('<QQq', data, at)
        if info & 0xffffffff != 8:
            raise HandoffError('Unsupported relocation type %d' % (info & 0xffffffff))
        out.append((target, addend & ((1 << 64) - 1)))
    return out, dyn


def _efi_map(e820, ram_bytes, reservations):
    """EFI descriptors from the measured E820 plus loader reservations
    (same precedence rules as the earlier laboratory builder)."""
    intervals = []
    for r in e820:
        if r['type'] == 1:
            start = (r['base'] + PAGE - 1) & ~(PAGE - 1)
            end = r['end'] & ~(PAGE - 1)
            if start < end:
                intervals.append((start, end, 0, 7, 8, 'E820 usable RAM'))
    for r in e820:
        if r['type'] == 1:
            continue
        kind = {2: 0, 3: 9, 4: 10, 5: 8}[r['type']]
        start = r['base'] & ~(PAGE - 1)
        end = (r['end'] + PAGE - 1) & ~(PAGE - 1)
        intervals.append((start, end, 1, kind, 8 if end <= ram_bytes else 1, 'E820 reserved'))
    for r in reservations:
        if r['start'] % PAGE or r['end'] % PAGE or r['start'] >= r['end']:
            raise HandoffError('Unaligned reservation %r' % r)
        intervals.append((r['start'], r['end'], 2, r['type'], 1 if r['type'] == 11 else 8, r['role']))
    descs = []
    points = sorted({p for i in intervals for p in i[:2]})
    for at, end in zip(points, points[1:]):
        cover = [i for i in intervals if i[0] <= at and end <= i[1]]
        if not cover:
            continue
        top = max(i[2] for i in cover)
        chosen = [i for i in cover if i[2] == top]
        if len({i[3:5] for i in chosen}) != 1:
            raise HandoffError('Conflicting reservations at %#x' % at)
        _, _, _, kind, attrs, role = chosen[-1]
        if descs and descs[-1]['end'] == at and (descs[-1]['type'], descs[-1]['attributes'], descs[-1]['role']) == (kind, attrs, role):
            descs[-1]['end'] = end
        else:
            descs.append(dict(type=kind, start=at, end=end, attributes=attrs, role=role))
    raw = b''.join(struct.pack('<II4Q', d['type'], 0, d['start'], 0, (d['end'] - d['start']) // PAGE,
                               d['attributes']) + bytes(8) for d in descs)
    return struct.pack('<QQI', len(raw), 48, 1) + bytes(12) + raw, descs


def _record(tag, payload):
    return struct.pack('<II', tag, len(payload)) + payload + bytes((-len(payload)) % 8)


def gpu_rom_input(profile, profile_path):
    """Optional, hash-bound captured ROM data; never an authorization record."""
    spec = profile.get('legacy_gpu_rom')
    if spec is None:
        return None
    path = Path(spec['path'])
    if not path.is_absolute():
        path = Path(profile_path).resolve().parent / path
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    if digest != spec['sha256']:
        raise HandoffError('Captured GPU ROM digest mismatch')
    if not 0x100 <= len(raw) <= 0x10000 or raw[:2] != b'\x55\xaa' or raw[2]*512 != len(raw):
        raise HandoffError('Invalid captured GPU ROM size/header')
    pcir, atom = struct.unpack_from('<H',raw,0x18)[0], struct.unpack_from('<H',raw,0x48)[0]
    if pcir+24 > len(raw) or atom+40 > len(raw) or raw[pcir:pcir+4] != b'PCIR' or raw[atom+4:atom+8] != b'ATOM':
        raise HandoffError('Captured GPU ROM lacks bounded PCIR/ATOM headers')
    vendor, device = struct.unpack_from('<HH',raw,pcir+4)
    if vendor != 0x1002 or device not in (0x13fa,0x13fb,0x13fc,0x13db,0x13dc):
        raise HandoffError('Captured GPU ROM is not a supported Prospero GPU candidate')
    return raw, dict(path=str(path),sha256=digest,bytes=len(raw),vendor=vendor,device=device,
                    checksum_mod256=sum(raw)&255,source=spec['source'],
                    scope='Captured memory copy, unchanged; no signature authentication or factory-ROM claim')


def generate(kernel, profile_path, out_dir, *, mpbs_selector=0x20, allow_unsupported=False):
    kernel = Path(kernel)
    data = kernel.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != SUPPORTED_KERNEL_SHA256 and not allow_unsupported:
        raise HandoffError('Kernel %s is not the supported 07.00 manu ELF' % digest)
    profile = json.loads(Path(profile_path).read_text())
    entry, phdrs = _elf(data)
    loads = [p for p in phdrs if p['type'] == 1]
    relocs, dyn = _relocations(data, loads, phdrs)
    image_end = max(s['vaddr'] + s['memsz'] for s in loads)
    first = min(s['vaddr'] for s in loads)
    pa = lambda va: va - KERNBASE

    # Loader allocations requested by the kernel's own constants.
    stack_pages = struct.unpack_from('<I', data, _file_offset(loads, STACK_PAGES_VA, 4))[0]
    if not 1 <= stack_pages <= 16:
        raise HandoffError('Unexpected kernel stack request %d' % stack_pages)
    lea = []
    for va in DPCPU_LEA:
        at = _file_offset(loads, va, 7)
        if data[at:at + 3] not in (bytes.fromhex('488d35'), bytes.fromhex('488d15')):
            raise HandoffError('DPCPU extent instruction changed')
        lea.append(va + 7 + struct.unpack_from('<i', data, at + 3)[0])
    dpcpu_bytes = (lea[1] - lea[0] + 0x3fff) & ~0x3fff
    env_pa = (pa(image_end) + PAGE - 1) & ~(PAGE - 1)
    module_pa = env_pa + PAGE
    free_pa = module_pa + PAGE
    alloc_end = free_pa + (stack_pages << 14) + dpcpu_bytes

    reservations = [
        dict(start=0, end=0x1000, type=0, role='Real-mode IVT/BDA'),
        dict(start=0x70000, end=0x100000, type=0, role='Loader stack, page tables, boot page, BIOS'),
        dict(start=LOADER_LOAD, end=LOADER_LOAD + (0x12000 if profile.get('legacy_gpu_rom') else 0x2000), type=2, role='Laboratory loader'),
        dict(start=pa(first) & ~(PAGE - 1), end=env_pa, type=2, role='Kernel image'),
        dict(start=env_pa, end=(alloc_end + PAGE - 1) & ~(PAGE - 1), type=2,
             role='Environment, module metadata, kernel stack and DPCPU'),
        # The 07.00 kernel's create_pagetables removes this range from its
        # direct map (80aa43b3), so the console memory map cannot offer it as
        # RAM: a page allocated there faults in pmap_zero_page.
        dict(start=0x64000000, end=0x64800000, type=0, role='Kernel direct-map hole'),
    ] + [dict(start=m['start'], end=m['end'], type=11, role='MMIO ' + m['name']) for m in profile['mmio']]
    efi, descs = _efi_map(profile['e820'], profile['ram_bytes'], reservations)

    # Fail closed against the kernel's bounded EFI-to-phys_avail converter
    # (model from the earlier laboratory, ps5lab/efi_vm.py).
    import sys
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from ps5lab.efi_vm import validate_native_efi
    validate_native_efi(efi)

    preload = b''.join(_record(t, v) for t, v in [
        (1, b'kernel\0'), (2, b'elf kernel\0'),
        (3, struct.pack('<Q', first)),                      # MODINFO_ADDR: runtime VA
        (4, struct.pack('<Q', image_end - first)),          # MODINFO_SIZE
        (0x9004, efi),                                      # MODINFOMD_EFI_MAP
        (0x8008, struct.pack('<Q', free_pa)),               # MODINFOMD_KERNEND (physical)
        (0x8006, struct.pack('<Q', env_pa)),                # MODINFOMD_ENVP (physical)
        (0x8002, data[:64]),                                # MODINFOMD_ELFHDR
        (0x8005, struct.pack('<Q', dyn['vaddr'])),          # MODINFOMD_DYNAMIC
    ]) + bytes(8)
    if len(preload) > PAGE:
        raise HandoffError('Preload metadata exceeds one page')

    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    blobs = []
    applied = 0
    for s in loads:
        image = bytearray(data[s['offset']:s['offset'] + s['filesz']])
        image += bytes(s['memsz'] - s['filesz'])
        for target, addend in relocs:
            if s['vaddr'] <= target and target + 8 <= s['vaddr'] + s['memsz']:
                struct.pack_into('<Q', image, target - s['vaddr'], addend)
                applied += 1
        path = out / ('segment-%d.bin' % s['index'])
        path.write_bytes(image)
        blobs.append(dict(path=path.name, pa=pa(s['vaddr']), size=len(image), role='PT_LOAD %d' % s['index']))
    low = bytearray(PAGE)
    for key, at in LOW_FIELDS.items():
        struct.pack_into('<Q', low, at - LOW_PAGE, 0)
    low[MPBS_SELECTOR_OFFSET] = mpbs_selector
    (out / 'boot-page.bin').write_bytes(low)
    (out / 'environment.bin').write_bytes(bytes(PAGE))
    (out / 'preload.bin').write_bytes(preload + bytes(PAGE - len(preload)))
    blobs += [dict(path='boot-page.bin', pa=LOW_PAGE, size=PAGE, role='Boot parameter page'),
              dict(path='environment.bin', pa=env_pa, size=PAGE, role='Kernel environment'),
              dict(path='preload.bin', pa=module_pa, size=PAGE, role='Module metadata')]

    mmap = bytes.fromhex(profile['multiboot_mmap_hex'])
    (out / 'expected-mmap.inc').write_text(''.join('        .byte %s\n' % ','.join(str(b) for b in mmap[i:i + 16])
                                                  for i in range(0, len(mmap), 16)))
    dmap_gib = max(4, -(-max(r['end'] for r in profile['e820'] if r['type'] == 1) // (1 << 30)))
    defines = dict(DMAP_PML4=DMAP_SLOT[0], DMAP_PDPT=DMAP_SLOT[1], TABLES=TABLES, TABLE_PAGES=5 + dmap_gib, DMAP_GIB=dmap_gib, STACK_TOP=STACK_TOP,
                   MODULE_PFN=module_pa >> 12, END_PFN=free_pa >> 12, ENTRY=entry)
    if DMAP_SLOT[1] + dmap_gib > 512:
        raise HandoffError('Direct map does not fit in one PDPT')
    if TABLES + defines['TABLE_PAGES'] * PAGE > LOW_PAGE or STACK_TOP + 12 > TABLES:
        raise HandoffError('Loader tables overlap the boot page or stack')
    gpu_rom = gpu_rom_input(profile,profile_path)
    if gpu_rom is not None:
        raw, gpu_rom_metadata = gpu_rom
        (out/'captured-gpu-rom.bin').write_bytes(raw)
        defines.update(GPU_ROM_BYTES=len(raw),
                       GPU_ROM_PCI_ID=(gpu_rom_metadata['device']<<16)|gpu_rom_metadata['vendor'])
    manifest = dict(schema='prospero-handoff-v1', kernel_sha256=digest, entry=entry,
                    kernbase=KERNBASE, slide=0, relocations_total=len(relocs), relocations_applied=applied,
                    relocations_outside_image=len(relocs) - applied, environment_pa=env_pa,
                    module_pa=module_pa, kernend_pa=free_pa, allocations_end_pa=alloc_end,
                    dmap_slot=list(DMAP_SLOT), dmap_globals=DMAP_GLOBALS,
                    stack_pages=stack_pages, dpcpu_bytes=dpcpu_bytes, mpbs_selector=mpbs_selector,
                    loader_defines=defines, blobs=blobs, ram_bytes=profile['ram_bytes'],
                    profile=str(profile_path), multiboot_mmap_sha256=hashlib.sha256(mmap).hexdigest(),
                    efi_descriptors=[{k: (hex(v) if isinstance(v, int) and k != 'type' else v) for k, v in d.items()}
                                     for d in descs],
                    laboratory_choices=LAB_CHOICES)
    if gpu_rom is not None:
        manifest['legacy_gpu_rom'] = gpu_rom_metadata
        manifest['loader_reservation'] = 0x12000
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=1))
    return manifest


def build_loader(manifest, out_dir, cc=None, ld=None):
    import shutil, subprocess
    import os
    cc = cc or ((shutil.which('clang') or 'clang.exe') if os.name == 'nt' else 'gcc')
    ld = ld or ((shutil.which('ld.lld') or 'ld.lld.exe') if os.name == 'nt' else 'ld')
    out = Path(out_dir)
    src = Path(__file__).with_name('loader.S')
    defs = ['-D%s=%#x' % (k, v) for k, v in manifest['loader_defines'].items()]
    obj = out / 'loader.o'
    cc_extra = ['--target=x86_64-elf'] if 'clang' in Path(cc).name.lower() else []
    ld_extra = ['--image-base=%#x' % LOADER_LOAD] if 'lld' in Path(ld).name.lower() else []
    subprocess.run([cc, *cc_extra, '-c', '-x', 'assembler-with-cpp', '-I', str(out), *defs, str(src), '-o', str(obj)],
                   check=True, capture_output=True)
    subprocess.run([ld, '-m', 'elf_x86_64', '-nostdlib', *ld_extra, '-Ttext=%#x' % LOADER_LOAD, '-e', '_start',
                    '--oformat=binary', str(obj), '-o', str(out / 'loader.bin')], check=True, capture_output=True)
    subprocess.run([ld, '-m', 'elf_x86_64', '-nostdlib', *ld_extra, '-Ttext=%#x' % LOADER_LOAD, '-e', '_start',
                    str(obj), '-o', str(out / 'loader.elf')], check=True, capture_output=True)
    nm_bin = str(Path(ld).with_name('llvm-nm.exe')) if 'lld' in Path(ld).name.lower() and Path(ld).with_name('llvm-nm.exe').exists() else (shutil.which('llvm-nm') or 'nm')
    nm = subprocess.run([nm_bin, str(out / 'loader.elf')], check=True, capture_output=True, text=True).stdout
    symbols = {name: int(addr, 16) for addr, _, name in (l.split() for l in nm.splitlines() if len(l.split()) == 3)}
    size = (out / 'loader.bin').stat().st_size
    if size > manifest.get('loader_reservation',0x2000):
        raise HandoffError('Loader exceeds its reservation')
    result = dict(path='loader.bin', size=size, exception_stop=symbols['exception_stop'],
                  e820_mismatch=symbols['e820_mismatch'])
    if 'GPU_ROM_BYTES' in manifest['loader_defines']:
        result['gpu_rom_mismatch'] = symbols['gpu_rom_mismatch']
    return result
