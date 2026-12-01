import copy
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest
from ps5lab.bootstrap_contract import (ContractError, captured_read, inspect_snapshot,
                                      verify_archive, validate_archived_entry)
from ps5lab.harness import ROOT


def fixture():
    data=bytes(5*4096)
    sha=lambda b:hashlib.sha256(b).hexdigest()
    metadata=dict(size=len(data),sha256=sha(data),kind='live RAM',
        sections=[dict(name='kernel_text',file_offset=0,size=4096,virtual_address='0xffff800000100000',source_sha256=sha(data[:4096])),
                  dict(name='kernel_data',file_offset=4096,size=4*4096,virtual_address='0xffff800000200000',source_sha256=sha(data[4096:]))],
        unmapped_data_ranges=[dict(start_page=2,end_page=3)],unmapped_data_pages=1)
    return data,metadata


class BootstrapContractTests(unittest.TestCase):
    def inspect(self,data,metadata):
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/'capture';path.write_bytes(data)
            return inspect_snapshot(path,metadata)

    def test_zeroes_do_not_resolve_missing_index_basis_or_establish_bootability(self):
        data,m=fixture();m.update(kind='claimed cold boot',entry='0xffff800000100000')
        r=self.inspect(data,m)
        self.assertEqual(r['byte_compatible_index_bases'],['image-relative','data-section-relative'])
        self.assertEqual(r['missing_index_basis'],'unspecified')
        self.assertEqual(r['zero_data_pages_observed'],4)
        self.assertEqual(r['missing_pages_declared'],1)
        self.assertIsNone(r['independently_bootable'])
        self.assertTrue(r['has_container_entry_metadata'])

    def test_layout_section_hash_and_missing_range_corruption_are_rejected(self):
        data,m=fixture()
        changes=[lambda x:x.update(sha256='0'*64),
                 lambda x:x['sections'][1].update(source_sha256='0'*64),
                 lambda x:x['sections'][1].update(file_offset=0),
                 lambda x:x['sections'][1].update(virtual_address=x['sections'][0]['virtual_address']),
                 lambda x:x.update(unmapped_data_pages=2),
                 lambda x:x['unmapped_data_ranges'][0].update(end_page=1000)]
        for change in changes:
            changed=copy.deepcopy(m);change(changed)
            with self.subTest(changed=changed),self.assertRaises(ContractError):self.inspect(data,changed)

    def test_explicit_missing_range_must_be_zero_in_every_range(self):
        data,m=fixture();data=bytearray(data);data[3*4096]=1
        m['unmapped_data_ranges']=[dict(start_page=1,end_page=2),dict(start_page=2,end_page=3)]
        m['unmapped_data_pages']=2;m['unmapped_data_page_index_basis']='data-section-relative'
        m['sha256']=hashlib.sha256(data).hexdigest()
        m['sections'][1]['source_sha256']=hashlib.sha256(data[4096:]).hexdigest()
        with self.assertRaisesRegex(ContractError,'contradicts'):self.inspect(data,m)

    def test_virtual_reads_do_not_invent_physical_backing_or_cross_section_bounds(self):
        data,m=fixture();r=self.inspect(data,m)
        self.assertEqual(captured_read(data,r['sections'],0xffff800000100000,8),bytes(8))
        self.assertIsNone(captured_read(data,r['sections'],0xffff800000100fff,8))
        self.assertIsNone(captured_read(data,r['sections'],0xffff900000100000,8))

    def test_manifest_pin_file_tampering_and_path_escape_are_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            root=Path(d);(root/'case').mkdir();(root/'case/state.json').write_bytes(b'original')
            m=dict(selected_runs={'case':dict(files={'state.json':hashlib.sha256(b'original').hexdigest()})})
            (root/'manifest.json').write_text(json.dumps(m))
            self.assertEqual(verify_archive(root)['verified_files'],1)
            with self.assertRaisesRegex(ContractError,'pinned'):verify_archive(root,'0'*64)
            (root/'case/state.json').write_bytes(b'forged')
            with self.assertRaisesRegex(ContractError,'hash mismatch'):verify_archive(root)
            m['selected_runs']['case']['files']={'../../outside':'0'*64}
            (root/'manifest.json').write_text(json.dumps(m))
            with self.assertRaisesRegex(ContractError,'escapes'):verify_archive(root)

    def test_relabelled_pass_flag_cannot_replace_actual_instruction_bytes(self):
        # Use real archived state, with fake capture bytes: no Sony execution.
        data=bytes(103546880)
        sections=[dict(file_start=0,file_end=len(data),virtual_start=0xffffffff9e3f0000,
                       virtual_end=0xffffffff9e3f0000+len(data))]
        with self.assertRaisesRegex(ContractError,'instruction bytes differ'):
            validate_archived_entry(ROOT/'evidence/phase12/custom',data,sections)
