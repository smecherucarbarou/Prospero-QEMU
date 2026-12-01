import struct
import unittest

from ps5lab.efi_guest_map import build_efi
from ps5lab.early_paging import NX
from ps5lab.globe_entry_probe import TABLES, make_tables
from ps5lab.globe_handoff import add_low_mapping
from ps5lab.globe_preload import map_ranges
from ps5lab.paging_diagnostics import audit_saved_loader, compare_tables, validate_loader_paging
from ps5lab.paging_harness import PAGE, diagnose


HIGH = 0xffffffff80000000
RAM = 16 << 20
STATE = dict(cr0=0x80010033, cr3=TABLES, cr4=0x20, efer=0xd00, cs=8)
E820 = [
    dict(base=0, end=0x9fc00, type=1),
    dict(base=0x9fc00, end=0x100000, type=2),
    dict(base=0x100000, end=RAM, type=1),
]


class LoaderPagingTests(unittest.TestCase):
    def setUp(self):
        self.plan = dict(ram_bytes=RAM,
                         segment_mapping=dict(segments=[
                             dict(index=1, link_vaddr=HIGH, staging_physical=0x400000,
                                  memory_bytes=PAGE, permissions='RX'),
                             dict(index=2, link_vaddr=HIGH + PAGE, staging_physical=0x401000,
                                  memory_bytes=PAGE, permissions='RW')]),
                         mappings=[dict(va=HIGH + 3 * PAGE, pa=0x403000, size=PAGE, role='Preload')],
                         quarantine_va_start=HIGH + 2 * PAGE, quarantine_va_end=HIGH + 3 * PAGE,
                         quarantine_pa_start=0x402000, quarantine_pa_end=0x403000,
                         old_unmapped_module_va=HIGH + 4 * PAGE,
                         physical_reservations=[
                             dict(start=start, end=end, efi_type=kind, role=role)
                             for start, end, kind, role in (
                                 (0, 0x100000, 0, 'BIOS'),
                                 (0x100000, 0x101000, 2, 'Loader'),
                                 (TABLES, TABLES + 16 * PAGE, 2, 'Tables'),
                                 (0x400000, 0x402000, 2, 'Image'),
                                 (0x402000, 0x403000, 0, 'Quarantine'),
                                 (0x403000, 0x404000, 2, 'Preload'))])
        _, self.plan['efi_descriptors'] = build_efi(E820, RAM, self.plan['physical_reservations'])
        tables, mapping = make_tables(self.plan['segment_mapping'], PAGE)
        tables, mapping = add_low_mapping(tables, mapping)
        self.tables, self.mapping = map_ranges(tables, mapping, self.plan['mappings'])

    def audit(self, tables=None, **kwargs):
        return validate_loader_paging(self.tables if tables is None else tables, self.plan,
                                      PAGE, STATE, 40, E820, **kwargs)

    def pte_offset(self, va):
        walk = diagnose([(TABLES, self.tables)], STATE, 40, va, 1)['parts'][0]['walk']
        return walk['steps'][-1]['entry_physical'] - TABLES

    def update_entry(self, at, entry):
        changed = bytearray(self.tables)
        struct.pack_into('<Q', changed, at, entry)
        return changed

    def test_loader_compares_all_owned_pages_and_unmapped_ranges(self):
        audit = self.audit(generated_mapping=self.mapping)
        self.assertTrue(audit['passed'])
        self.assertEqual(audit['ownership']['mapped_4k_pages'], 7)
        self.assertEqual(audit['entries_examined'], len(self.tables) // 8)
        self.assertIn((HIGH + 2 * PAGE, HIGH + 3 * PAGE), audit['unmapped_ranges'])
        self.assertGreater(audit['efi_descriptor_count'], 0)

    def test_loader_rejects_missing_unexpected_or_wrong_permission_leaf(self):
        code = self.pte_offset(HIGH)
        hole = self.pte_offset(HIGH + 2 * PAGE)
        for offset, value, reason in (
                (code, 0, 'Missing virtual leaf'),
                (hole, 0x402001 | NX, 'Unexpected virtual leaf'),
                (code, 0x400003, 'permissions differ')):
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                self.audit(self.update_entry(offset, value))

    def test_loader_rejects_invalid_pml4_bits_and_uncaptured_child(self):
        for entry, detail in ((0x201083, 'PA 0x200000.*PS reserved'),
                              (0x210003, 'Physical bytes not captured: 0x210000')):
            with self.subTest(entry=entry), self.assertRaisesRegex(ValueError, detail):
                self.audit(self.update_entry(0, entry))

    def test_loader_rejects_overlapping_reservations_and_stale_efi(self):
        reservations = self.plan['physical_reservations']
        reservations.append(dict(start=0x401000, end=0x402000, role='Duplicate image owner'))
        with self.assertRaisesRegex(ValueError, 'Overlapping owners'):
            self.audit()
        reservations.pop()
        self.plan['efi_descriptors'] = []
        with self.assertRaisesRegex(ValueError, 'EFI descriptors disagree'):
            self.audit()

    def test_loader_rejects_alias_even_when_declared_by_builder(self):
        at = self.pte_offset(HIGH + PAGE)
        self.plan['segment_mapping']['segments'][1]['staging_physical'] = 0x400000
        with self.assertRaisesRegex(ValueError, 'Physical page 0x400000 has multiple virtual owners'):
            self.audit(self.update_entry(at, 0x400003 | NX))

    def test_loader_rejects_ram_hole_even_when_declared_by_builder(self):
        at = self.pte_offset(HIGH + PAGE)
        self.plan['segment_mapping']['segments'][1]['staging_physical'] = 0xa0000
        with self.assertRaisesRegex(ValueError, 'PA 0xa0000 outside measured usable RAM'):
            self.audit(self.update_entry(at, 0xa0003 | NX))

    def test_saved_audit_accepts_accessed_bit_and_rejects_mapping_change(self):
        at = self.pte_offset(HIGH)
        entry, = struct.unpack_from('<Q', self.tables, at)
        observed = self.update_entry(at, entry | 0x20)
        missing = 0xffff800000000000
        result = audit_saved_loader(self.plan, PAGE, self.tables, observed, STATE, 40, E820, missing, 8)
        self.assertEqual(result['hardware_ad_entries_changed'], 1)
        self.assertEqual(result['initial_walk'], result['captured_walk'])
        self.assertFalse(result['captured_walk']['allowed'])
        for initial, changed in ((self.tables, self.update_entry(at, entry | 2)), (observed, self.tables)):
            with self.assertRaisesRegex(ValueError, 'Non-hardware mapping change'):
                compare_tables(initial, changed)
