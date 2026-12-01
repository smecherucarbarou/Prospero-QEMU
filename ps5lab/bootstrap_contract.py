"""Offline, evidence-bound snapshot/entry audit. Never launches or repairs a guest.

Byte identity, architectural viability and an authentic loader ABI are distinct
results. In particular, zero padding is not proof of captured memory contents.
"""
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

from .harness import ROOT, sha256, tool
from .gs_bootstrap import cpu_state, walk
from .sony_experiment import CAPTURE_HASH, CAPTURE_BYTES, ENTRY, VA, PHYS, verify_observation


class ContractError(ValueError):
    pass


PHASE12_MANIFEST_SHA256 = '8b42237d4d2e19edce7005ea1d54e9accb2e656821ddeddfab4e63f20e51ecb9'
CAPTURE_METADATA_SHA256 = '96379ea792634a0ef9362b9fd3061dcb5ee3740b33f45455cc2d5a414a3b9487'


def digest(data):
    return hashlib.sha256(data).hexdigest()


def integer(value):
    if type(value) is int and value >= 0:
        return value
    if isinstance(value, str):
        number = int(value, 0)
        if number >= 0:
            return number
    raise ContractError('Expected a nonnegative integer')


def inspect_snapshot(image, metadata):
    """Validate ranges/hashes without promoting metadata into a boot contract."""
    data = Path(image).read_bytes()
    if len(data) != integer(metadata['size']) or digest(data) != metadata['sha256']:
        raise ContractError('Snapshot size/hash mismatch')
    sections = []
    for s in metadata['sections']:
        start, size, virtual = (integer(s[k]) for k in ('file_offset', 'size', 'virtual_address'))
        if not size or start + size > len(data) or virtual + size > 1 << 64:
            raise ContractError('Section outside snapshot/address space')
        if any(start < p['file_end'] and p['file_start'] < start + size or
               virtual < p['virtual_end'] and p['virtual_start'] < virtual + size for p in sections):
            raise ContractError('Overlapping snapshot sections')
        value = digest(data[start:start + size])
        if value != s['source_sha256']:
            raise ContractError('Section hash mismatch: ' + s['name'])
        sections.append(dict(name=s['name'], file_start=start, file_end=start+size,
            virtual_start=virtual, virtual_end=virtual+size, sha256=value))
    ordered = sorted(sections, key=lambda s: s['file_start'])
    if not ordered or ordered[0]['file_start'] or ordered[-1]['file_end'] != len(data) or any(
            a['file_end'] != b['file_start'] for a, b in zip(ordered, ordered[1:])):
        raise ContractError('Section inventory does not cover the snapshot')
    data_sections = [s for s in sections if s['name'] == 'kernel_data']
    if len(data_sections) != 1:
        raise ContractError('Expected one documented data section')
    region = data_sections[0]
    # The supplied JSON does not specify a page-index origin. Keep both viable
    # interpretations; even zero bytes in both cannot resolve that ambiguity.
    page_bytes = 4096
    count = 0
    candidates = []
    previous = 0
    for r in metadata['unmapped_data_ranges']:
        first, end = integer(r['start_page']), integer(r['end_page'])
        if first >= end or first < previous:
            raise ContractError('Invalid/overlapping missing-page ranges')
        previous = end
        count += end-first
        for basis, origin in (('image-relative', 0), ('data-section-relative', region['file_start'])):
            start, finish = origin+first*page_bytes, origin+end*page_bytes
            within = region['file_start'] <= start < finish <= region['file_end']
            zero = within and not any(data[start:finish])
            candidates.append(dict(index_basis=basis, file_start=start, file_end=finish,
                within_data_section=within, zero_bytes_verified=zero,
                virtual_start=region['virtual_start']+start-region['file_start'] if within else None,
                virtual_end=region['virtual_start']+finish-region['file_start'] if within else None))
    if count != integer(metadata['unmapped_data_pages']):
        raise ContractError('Missing-page count mismatch')
    basis = metadata.get('unmapped_data_page_index_basis')
    if basis not in (None, 'image-relative', 'data-section-relative'):
        raise ContractError('Unrecognized missing-page index basis')
    viable = [b for b in ('image-relative','data-section-relative') if
              all(c['zero_bytes_verified'] for c in candidates if c['index_basis'] == b)]
    if count and (not viable or basis is not None and basis not in viable):
        raise ContractError('Missing-page metadata contradicts observed bytes')
    zero_pages = sum(not any(data[i:i+page_bytes]) for i in range(
        region['file_start'], region['file_end'], page_bytes))
    return dict(bytes=len(data), sha256=digest(data), kind_declared=metadata.get('kind'),
        sections=sections, missing_pages_declared=count, missing_bytes_at_inferred_unit=count*page_bytes,
        missing_page_unit=page_bytes, page_unit_explicit_in_metadata=False,
        page_unit_evidence='4 KiB inferred from data size / end page index; not a Sony kernel page-size assertion',
        missing_index_basis=basis or 'unspecified', missing_range_candidates=candidates,
        byte_compatible_index_bases=viable,
        zero_data_pages_observed=zero_pages,
        zero_pages_are_not_a_capture_validity_bitmap=True,
        has_container_entry_metadata='entry' in metadata or 'entry_point' in metadata,
        is_elf=data[:4] == b'\x7fELF', independently_bootable=None)


def captured_read(data, sections, address, size):
    for s in sections:
        if s['virtual_start'] <= address and address+size <= s['virtual_end']:
            offset = s['file_start']+address-s['virtual_start']
            return data[offset:offset+size]
    return None


def checked_path(root, relative):
    path = (Path(root)/relative).resolve()
    if not path.is_relative_to(Path(root).resolve()):
        raise ContractError('Evidence path escapes archive')
    return path


def verify_archive(root, expected_manifest_sha256=None):
    root = Path(root)
    if expected_manifest_sha256 is not None and sha256(root/'manifest.json') != expected_manifest_sha256:
        raise ContractError('Phase 12 manifest is not the pinned starting-commit evidence')
    manifest = json.loads((root/'manifest.json').read_text())
    total = 0
    for label, selection in manifest['selected_runs'].items():
        directory = checked_path(root, label)
        for name, expected in selection['files'].items():
            path = checked_path(directory, name)
            if sha256(path) != expected:
                raise ContractError('Archived evidence hash mismatch: ' + str(path))
            total += 1
    return dict(manifest_sha256=sha256(root/'manifest.json'), verified_files=total,
        authenticity_scope='Integrity against the versioned Phase 12 manifest, not a Sony signature')


def validate_archived_entry(directory, data, sections):
    """Recheck actual trace/bytes/tables, without rerunning Sony or trusting pass flags."""
    directory = Path(directory)
    read = lambda n: json.loads((directory/n).read_text())
    history, observation, report, analysis = (read(n) for n in
        ('bootstrap-history.json', 'entry-observation.json', 'report.json', 'bootstrap-analysis.json'))
    if not verify_observation(observation, report)['passed']:
        raise ContractError('Original instruction observation failed verification')
    trace = (directory/'qemu-trace.log').read_text()
    states = [cpu_state(m.group(1)) for m in re.finditer(
        r'^Trace 0: [^\n]+\n(.*?^EFER=[0-9a-f]+[^\n]*\n)', trace, re.M|re.S)]
    records = analysis['full_history']
    if len(states) != len(records) or len(states) != 106:
        raise ContractError('Incomplete archived instruction sequence')
    for state, record in zip(states, records):
        if any(record['registers'].get(k) != v for k, v in state.items()):
            raise ContractError('CPU log and normalized architectural state differ')
        expected = bytes.fromhex(record['bytes_hex'])
        if not expected or captured_read(data, sections, state['rip'], len(expected)) != expected:
            raise ContractError('Archived instruction bytes differ from snapshot')
    snapshots = {s['label']: s for s in history['snapshots']}
    handoff = snapshots['kernel-handoff']['registers']
    required = ['rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',*(f'r{i}' for i in range(8,16)),
                'rip','eflags','cs','ss','ds','es','fs','gs','fs_base','gs_base','k_gs_base','cr0','cr3','cr4','efer']
    if any(k not in handoff for k in required):
        raise ContractError('Missing architectural register at handoff')
    if handoff['rip'] != ENTRY or handoff['cr3'] != 0x80000:
        raise ContractError('Unexpected experimental entry state')
    if not (handoff['cr0'] & 0x80000001 == 0x80000001 and handoff['cr4'] & 0x20 and
            handoff['efer'] & 0x500 == 0x500 and 'CS64' in snapshots['kernel-handoff']['monitor']):
        raise ContractError('Observed handoff is not long mode')
    tables = (directory/'bootstrap-tables.bin').read_bytes()
    if sha256(directory/'bootstrap-tables.bin') != observation['bootstrap_tables_sha256']:
        raise ContractError('Bootstrap tables differ')
    mappings = {hex(a): walk(tables, handoff['cr3'], a) for a in
        (0,0x472,handoff['rsp']-8,handoff['rsp']+8,ENTRY,0xffffffffa1131000-8,0x9bf4c,0x9bf54,0x9b6f4)}
    for name, translated in mappings.items():
        if not translated.get('translated'):
            raise ContractError('Entry access is not mapped: '+name)
    writable = lambda address: all(e['value'] & 2 for e in mappings[hex(address)]['entries'])
    if not all(writable(a) for a in (0x472,handoff['rsp']-8,0xffffffffa1131000-8)):
        raise ContractError('Observed entry write lacks a writable mapping')
    stack = bytes.fromhex(observation['entry_stack_hex'])
    if len(stack) < 12:
        raise ContractError('Truncated entry stack')
    stack_words = struct.unpack_from('<III', stack)
    final = snapshots['before-failing-inc']['registers']
    if not (final['rax'] == 0xf000ff53f000ff53 and final['rip'] == 0xffffffff9ea9263d):
        raise ContractError('Unexpected execution frontier')
    return dict(registers=handoff, descriptor_state=snapshots['kernel-handoff']['monitor'],
        mappings=mappings, stack_words=list(stack_words),
        stack_word_meanings='page-number interpretation is from the experimental reference; opcode reads are proven',
        kernel_stack_top=0xffffffffa1131000, original_stack_contents_unknown=True,
        retired=105, instruction_attempts=106, first_fault=report['analysis']['first_fault'],
        original_cpu_context=False, original_page_tables=False,
        architectural_preconditions=[
            dict(element='CPU mode',evidence_class='observed',satisfied_in_experiment=True,
                 condition='CR0.PE/PG, CR4.PAE, EFER.LME/LMA and CS64 active; exact Sony values unknown'),
            dict(element='privilege',evidence_class='observed',satisfied_in_experiment=handoff['cs']&3==0,
                 condition='CPL0 for privileged initialization; original selector numbers unknown'),
            dict(element='instruction/BDA/parameter mappings',evidence_class='observed plus original opcode accesses',
                 satisfied_in_experiment=True,condition='Entry fetch, low BDA write, absolute parameter reads mapped'),
            dict(element='loader and temporary kernel stacks',evidence_class='observed plus original opcode accesses',
                 satisfied_in_experiment=True,condition='Writable RSP-8 and kernel bootstack; +4/+8 loader reads mapped'),
            dict(element='GS consumer on reached path',evidence_class='observed failure',satisfied_in_experiment=False,
                 condition='GS:[0] yields a value unusable by INC; GS_BASE zero is architecturally valid itself'),
            dict(element='RFLAGS',evidence_class='original opcode plus observed steps',satisfied_in_experiment=True,
                 condition='Entry forces flags to 2; that is not proof of every required original interrupt/platform state'),
        ],
        authentic_contract_verified=False, source='Phase 12 owned-QEMU execution, not console CPU state')


def entry_inventory(data, sections):
    windows = (('initialization_candidate', ENTRY, 0x30),
               ('wakeup_candidate', VA+0x10, 0x7e),
               ('context_restore_candidate', 0xffffffff9e6428f0, 0x143))
    result = []
    ndisasm = tool('ndisasm', [])
    for role, address, length in windows:
        code = captured_read(data, sections, address, length)
        if code is None:
            raise ContractError('Entry-analysis bytes outside capture')
        decoded = subprocess.check_output([ndisasm,'-b64','-w','-o',str(address),'-'],input=code).decode().splitlines()
        result.append(dict(role_inferred=role, address=address, bytes=length, sha256=digest(code),
            disassembly=decoded, executed_in_phase13=False,
            independent_boot_contract=False))
    return result


def resume_dependencies(data, sections):
    # Offsets here describe actual MOV operands in the disassembly, not a
    # hypothesized C structure or an instruction to write/restore these values.
    read = lambda a,n: captured_read(data,sections,a,n)
    context = int.from_bytes(read(0xffffffffa188f120,8),'little')
    root = int.from_bytes(read(0xffffffffa1f37e60,8),'little')
    gdtr_limit = int.from_bytes(read(0xffffffffa188f1a0,2),'little')
    gdtr_base = int.from_bytes(read(0xffffffffa188f1a2,8),'little')
    return dict(
        context_argument=dict(slot=0xffffffffa188f120,value=context,
            source_instruction=0xffffffff9e3f005f,
            required_read_extent_from_restore_opcodes=0x144,
            backing_in_captured_virtual_spans=read(context,0x144) is not None),
        initial_cr3_operand=dict(slot=0xffffffffa1f37e60,value=root,
            source_instruction=0xffffffff9e6428f0,
            evidence_class='Scalar in captured memory; not a synchronized CPU-register capture',
            original_physical_root_page_identified=False),
        gdtr_operands=dict(limit=gdtr_limit,base=gdtr_base,
            table_bytes_in_captured_virtual_spans=read(gdtr_base,gdtr_limit+1) is not None,
            evidence_class='Captured globals used by candidate wakeup code; original live CPU GDTR not established'),
        performed=False,documented_complete_resume_contract=False)


def missing_state():
    return [
        dict(id='cold_entry_abi', needed='Original entry ABI and matching initial data/BSS state for this exact build',
             status='not established', evidence='Live metadata; early runtime branch; no original loader record'),
        dict(id='gs_runtime', needed='Authentic early GS contract and coherent backing objects if this path is intended',
             status='not established', evidence='GS:[0] consumed before reached GS initialization; no expected value inferred'),
        dict(id='snapshot_validity', needed='Explicit page index basis, validity bitmap and contents of unavailable required pages',
             status='missing', evidence='688 unavailable pages; zero bytes do not restore their contents'),
        dict(id='original_cpu_checkpoint', needed='If resuming: synchronized original per-CPU registers/MSRs/descriptors and resume ABI',
             status='not identified', evidence='QEMU snapshots are experimental; capture inventory is text/data only'),
        dict(id='original_translation', needed='If resuming: original page tables and virtual-to-physical backing inventory',
             status='not identified', evidence='Flat virtual spans and newly constructed laboratory tables'),
        dict(id='runtime_backing', needed='Required threads/per-CPU/heap/stacks and their recursively referenced backing memory',
             status='incomplete', evidence='Selected original qwords point outside the captured virtual spans'),
        dict(id='loader_metadata', needed='Original low-memory parameters and coherent preload/memory-map metadata',
             status='not established', evidence='Current loader clears parameters/metadata; reference creates experimental values'),
        dict(id='platform_state', needed='Documented compatible CPU/platform/hypervisor state and interfaces',
             status='not established', evidence='PC/EPYC lab profile; original console state/device checkpoint absent'),
    ]


def audit_contract(image, metadata_path, evidence_root):
    metadata_path, image, evidence_root = Path(metadata_path), Path(image), Path(evidence_root)
    before = {str(p):sha256(p) for p in (image, metadata_path)}
    if before[str(metadata_path)] != CAPTURE_METADATA_SHA256:
        raise ContractError('Capture metadata differs from the reviewed Phase 12 input')
    metadata = json.loads(metadata_path.read_text())
    snapshot = inspect_snapshot(image, metadata)
    if snapshot['sha256'] != CAPTURE_HASH or snapshot['bytes'] != CAPTURE_BYTES:
        raise ContractError('This entry audit is restricted to the exact authorized capture')
    authorization = json.loads((ROOT/'evidence/phase11/authorization.json').read_text())
    if authorization.get('execution_authorized') is not True or authorization['artifacts']['kernel']['sha256'] != snapshot['sha256']:
        raise ContractError('Authorized artifact identity differs')
    integrity = verify_archive(evidence_root, PHASE12_MANIFEST_SHA256)
    data = image.read_bytes()
    entries = {name:validate_archived_entry(evidence_root/name, data, snapshot['sections']) for name in ('custom','upstream')}
    if entries['custom'] != entries['upstream']:
        raise ContractError('Custom/upstream entry state differs')
    h = json.loads((evidence_root/'custom/bootstrap-history.json').read_text())
    references = []
    for slot in (0xffffffffa199b098,0xffffffffa1fb8f00):
        raw = captured_read(data, snapshot['sections'], slot, 8)
        target = int.from_bytes(raw,'little')
        observed = h['producer_memory'].get(f'{target:016x}')
        references.append(dict(slot=slot, qword=target, bytes_hex=raw.hex(),
            target_in_captured_virtual_spans=captured_read(data,snapshot['sections'],target,8) is not None,
            experimental_target_read_hex=observed,
            semantic_type='Not assigned; raw qword and observed code use only',
            original_physical_mapping_unknown=True))
    source_root = ROOT/'third_party/ps5-kernel-qemu'
    ref_audit = json.loads((evidence_root/'reference-audit.json').read_text())
    for name, expected in ref_audit['files'].items():
        if sha256(source_root/name) != expected:
            raise ContractError('Read-only reference changed: '+name)
    contract_path = source_root/'ps5_wp2/wp2_loader_contract.json'
    ref_contract = json.loads(contract_path.read_text())
    config = json.loads((ROOT/'configs/boot/reference-1360.json').read_text())
    independent_loader = ROOT/'build/phase11/loader/loader.bin'
    if sha256(independent_loader) != authorization['artifacts']['loader']['sha256']:
        raise ContractError('Independent loader identity changed')
    comparisons = [
        dict(element='long mode and segments', category='standard x86-64',
             current='observed CR0.PG/PE, CR4.PAE, EFER.LMA/LME; flat CS64',
             reference='trampoline constructs GDT and long mode', original='Exact Sony entry selectors/control values unknown'),
        dict(element='mapping', category='loader-specific',
             current='observed identity/KVA/4 GiB DMAP laboratory tables',
             reference='1 GiB identity/KVA/DMAP source-built tables', original='Original tables/physical backing not captured'),
        dict(element='entry stack', category='code-observed plus reference interpretation',
             current=entries['custom']['stack_words'], reference=ref_contract['loader_stack_args'],
             original='Reads at +4/+8 proven; page-number roles inferred from downstream analysis, not original loader documentation'),
        dict(element='GS and backing state', category='reference assumption',
             current={k:entries['custom']['registers'][k] for k in ('gs_base','k_gs_base','fs_base')},
             reference=config['handoff']['gs_base']+' constructed scratch; inactive GS zero',
             original='No authenticated early GS/thread/pcpu contract'),
        dict(element='preload metadata', category='loader-specific',
             current='cleared page after complete 103546880-byte capture; low params cleared',
             reference=ref_contract['preload_metadata'],
             original='Reference values describe a different 65224704-byte reconstructed image; not transferable'),
        dict(element='integrity/security behavior', category='behavior-changing reference modifications',
             current='no Sony instruction patches',
             reference='676 patch records, including CFI disabling; hypercall substitutions and ACPI signature changes',
             original='Not reproduced; does not establish an authentic loader ABI'),
    ]
    current_modulep = entries['custom']['stack_words'][1] << 12
    reference_modulep = integer(config['handoff']['metadata_phys'])
    comparisons.append(dict(element='image extent and metadata placement',category='incompatible image assumption',
        current=dict(capture_bytes=CAPTURE_BYTES,relocation_physical_start=PHYS,
                     relocation_physical_end=PHYS+CAPTURE_BYTES,modulep=current_modulep),
        reference=dict(reconstructed_image_bytes=65224704,modulep=reference_modulep),
        reference_metadata_inside_current_relocated_capture=PHYS<=reference_modulep<PHYS+CAPTURE_BYTES,
        original='Neither experiment identifies the original console physical allocation'))
    after = {str(p):sha256(p) for p in (image, metadata_path)}
    if before != after:
        raise ContractError('Input changed during read-only audit')
    return dict(schema='ps5lab-bootstrap-audit-v1', integrity_verified=True, integrity=integrity,
        inputs_unchanged=True, input_sha256=before, authorization_record_sha256=sha256(ROOT/'evidence/phase11/authorization.json'),
        snapshot=snapshot, entry_candidates=entry_inventory(data,snapshot['sections']),
        resume_dependencies=resume_dependencies(data,snapshot['sections']),
        experimental_entry=entries['custom'], selected_external_qwords=references,
        loader_comparison=comparisons, missing_state=missing_state(),
        provenance=dict(capture_metadata_sha256=sha256(metadata_path), reference_contract_sha256=sha256(contract_path),
                        original_loader_provided=False, original_cpu_checkpoint_identified=False),
        decision=dict(selected='B', existing_capture_supports_authentic_independent_initialization=False,
            authentic_resume_supported=False, limited_original_instruction_execution_reproducible=True,
            independent_bootability='not established; supplied live data fails the tested minimal cold-entry experiment',
            another_sony_run_justified=False, sony_executed_in_phase13=False,
            recommendation='Stop this cold-boot path until original entry/data contract or a coherent documented checkpoint is supplied',
            caveat='Insufficient current evidence; not a proof that every possible future authorized state must fail'),
        furthest_verified=dict(source='Phase 12 evidence revalidated offline',retired=105,first_fault='GP(0) at ffffffff9ea9263d'))
