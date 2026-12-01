"""Exercise the page audit against the preserved original-kernel QEMU capture."""
import copy
import json
from pathlib import Path
import tempfile
import unittest
from zipfile import ZipFile

from ps5lab.tmr_pmap_audit import audit_tmr_memory


ROOT=Path(__file__).resolve().parents[1]
EVIDENCE=ROOT/'evidence/tmr-memory-correction'


class TmrPmapAuditTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.report=json.loads((EVIDENCE/'audit-input.json').read_text())
        cls.ram=json.loads((ROOT/'evidence/globe700-sony-msr/profiles/ram-report.json').read_text())
        cls.temporary=tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.physical=[]
        with ZipFile(EVIDENCE/'capture.zip') as capture:
            for phase,row in cls.report['tmr_gap_snapshots'].items():
                name=Path(row['path']).name
                path=Path(cls.temporary.name)/name
                path.write_bytes(capture.read(name))
                row['path']=str(path)
            for row in cls.report['pmap_final_regions']:
                cls.physical.append((row['pa'],capture.read(Path(row['path']).name)))

    def test_live_gap_pages_and_original_code_translations(self):
        proof=audit_tmr_memory(self.report,self.ram,self.physical)
        self.assertEqual(proof,json.loads((EVIDENCE/'page-audit.json').read_text()))
        self.assertEqual([p['pa'] for p in proof['pages']],
                         [hex(pa) for pa in range(0x165e2000,0x165f0000,4096)])
        self.assertTrue(all(p['entry_zero'] and p['stop_zero'] and p['same_at_checkpoints']
                            and len(p['native_aliases'])==2 for p in proof['pages']))
        self.assertFalse(proof['allocation_granted'])
        self.assertEqual([p['pa'] for p in proof['code_pages']],['0x10284000','0x102a1000'])

    def test_reservations_efi_conflicts_and_invalid_provenance_are_rejected(self):
        for conflict in ('reservation','efi','allocation','snapshot','mapping'):
            report=copy.deepcopy(self.report)
            plan=report['handoff']['plan']
            if conflict=='reservation':
                plan['physical_reservations'].append(dict(start=0x165e2000,end=0x165e3000,role='reserved control'))
            elif conflict=='efi':
                next(x for x in plan['efi_descriptors'] if x['physical']<=0x165e2000<x['end'])['type']=2
            elif conflict=='allocation':
                next(x for x in plan['pmap_regions'] if x['pa']==0x16581000)['size']-=4096
            elif conflict=='snapshot':
                report['tmr_gap_snapshots']['entry']['sha256']='0'*64
            else:
                report['native_cr3_kernel_map_lab']['tmr_continuation_pages'][0]['pa']+=4096
            with self.subTest(conflict=conflict),self.assertRaises((ValueError,StopIteration)):
                audit_tmr_memory(report,self.ram,self.physical)
