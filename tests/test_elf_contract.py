"""Independent ELF fixtures for boundaries relevant to stopped-CPU staging."""
from pathlib import Path
import struct
import tempfile
import unittest

from ps5lab.elf_contract import ElfContractError, inspect_elf64, staging_plan

BASE=0xffffffff80200000


def fixture(path, *, entry=BASE+0x100, memsz=0x1000, bad_relocation=False, bad_alignment=False):
    data=bytearray(0x2000)
    ident=b'\x7fELF\x02\x01\x01\x09'+bytes(8)
    struct.pack_into('<16sHHIQQQIHHHHHH',data,0,ident,2,62,1,entry,64,0,0,64,56,3,0,0,0)
    # Deliberately empty PHDR: recoverable loads, but an explicit warning.
    struct.pack_into('<II6Q',data,64,6,4,0,0,0,0,0,0)
    struct.pack_into('<II6Q',data,120,1,5,0x1000,BASE+int(bad_alignment),BASE,0x1000,memsz,4096)
    struct.pack_into('<II6Q',data,176,2,4,0x1200,BASE+0x200,BASE+0x200,64,64,8)
    data[0x1100]=0xc3
    for i,(tag,value) in enumerate(((7,BASE+0x300),(8,24),(9,24),(0,0))):
        struct.pack_into('<qQ',data,0x1200+i*16,tag,value)
    struct.pack_into('<QQq',data,0x1300,BASE+(0x1000 if bad_relocation else 0x800),8,-2145386240)
    path.write_bytes(data)


class ElfContractTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.addCleanup(self.temp.cleanup)
        self.path=Path(self.temp.name)/'independent.elf'

    def test_file_backed_entry_and_lab_map_do_not_authenticate_physical_contract(self):
        fixture(self.path);r=inspect_elf64(self.path);p=staging_plan(r)
        self.assertEqual(r['entry_file_offset'],0x1100)
        self.assertTrue(r['ancillary_warnings'])
        self.assertTrue(r['relocation_targets_covered'])
        self.assertEqual(p['segments'][0]['declared_paddr'],BASE)
        self.assertEqual(p['segments'][0]['staging_physical'],0x10000000)
        self.assertFalse(p['execution_permitted'])
        self.assertFalse(r['original_header_authenticated'])

    def test_first_relocation_at_memory_end_is_reported_outside_not_extended(self):
        fixture(self.path,bad_relocation=True);r=inspect_elf64(self.path)
        self.assertEqual(r['invalid_relocation_target_count'],1)
        self.assertFalse(r['relocation_targets_covered'])
        self.assertEqual(r['program_headers'][1]['memsz'],0x1000)
        self.assertFalse(staging_plan(r)['relocations_applied'])

    def test_entry_in_zero_fill_is_not_accepted_as_file_backed_code(self):
        fixture(self.path,entry=BASE+0x1000,memsz=0x2000)
        with self.assertRaises(ElfContractError):inspect_elf64(self.path)

    def test_misalignment_and_out_of_ram_staging_are_rejected(self):
        fixture(self.path,bad_alignment=True)
        with self.assertRaises(ElfContractError):inspect_elf64(self.path)
        fixture(self.path);r=inspect_elf64(self.path)
        with self.assertRaises(ElfContractError):staging_plan(r,origin=0x20000000,ram_bytes=0x20000000)


if __name__=='__main__':unittest.main()
