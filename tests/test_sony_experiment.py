import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from ps5lab.harness import sha256
from ps5lab.sony_experiment import (CAPTURE_HASH,REFERENCE_LOADER_HASH,preflight,run_experiment,verify_observation)

FIXTURE=Path(__file__).parent/'fixtures/sony'


class SonyExperimentTests(unittest.TestCase):
    def test_existing_cfi_patcher_is_blocked_before_qemu_even_with_consent(self):
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder)
            for name in ('qemu.exe','kernel.bin','loader.elf'):(root/name).write_bytes(b'fixture')
            hashes=lambda p:REFERENCE_LOADER_HASH if Path(p).name=='loader.elf' else '0'*64
            run=root/'run';run.mkdir()
            with patch('ps5lab.sony_experiment.sha256',side_effect=hashes),patch('ps5lab.sony_experiment.audit_inputs',return_value={}),\
                    patch('ps5lab.sony_experiment.new_run',return_value=run),patch('ps5lab.sony_experiment.QemuSession') as session:
                result=run_experiment('Reference',root/'qemu.exe',root/'kernel.bin',root/'loader.elf',root/'consent.json')
            session.assert_not_called()
            self.assertIn('REFERENCE_LOADER_SECURITY_PATCH',result['blocked'])
            self.assertFalse(result['qemu_started'])

    def test_unreviewed_images_and_loaders_are_not_approved_by_arbitrary_manifest(self):
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder)
            for name in ('qemu.exe','kernel.bin','loader.bin','trusted.bin'):(root/name).write_bytes(b'fixture')
            with self.assertRaisesRegex(ValueError,'UNREVIEWED_KERNEL'):
                preflight('Custom',root/'qemu.exe',root/'kernel.bin',root/'loader.bin',root/'consent.json')
            with patch('ps5lab.sony_experiment.sha256',side_effect=lambda p:CAPTURE_HASH if Path(p).name=='kernel.bin' else Path(p).name),\
                    patch('ps5lab.sony_experiment.build_loader',return_value=root/'trusted.bin'):
                # Even a claimed matching digest cannot override the pinned size.
                with self.assertRaisesRegex(ValueError,'UNREVIEWED_KERNEL'):
                    preflight('Custom',root/'qemu.exe',root/'kernel.bin',root/'loader.bin',root/'consent.json')
                with patch('ps5lab.sony_experiment.CAPTURE_BYTES',len(b'fixture')):
                    with self.assertRaisesRegex(ValueError,'UNREVIEWED_LOADER'):
                        preflight('Custom',root/'qemu.exe',root/'kernel.bin',root/'loader.bin',root/'consent.json')

    def test_real_original_instruction_capture_and_failure_are_recomputable(self):
        provenance=json.loads((FIXTURE/'provenance.json').read_text())
        for name,digest in provenance['files'].items():self.assertEqual(sha256(FIXTURE/name),digest)
        observation=json.loads((FIXTURE/'entry-observation.json').read_text())
        report=json.loads((FIXTURE/'report.json').read_text())
        self.assertTrue(verify_observation(observation,report)['passed'])
        trace=(FIXTURE/'qemu-trace.log').read_text()
        self.assertIn('v=0d e=0000 i=0 cpl=0 IP=0008:ffffffff9ea9263d',trace)
        self.assertIn('Triple fault',trace)

    def test_banner_text_and_claimed_pass_do_not_replace_source_execution_proof(self):
        obs=json.loads((FIXTURE/'entry-observation.json').read_text())
        report=json.loads((FIXTURE/'report.json').read_text())
        changes=[lambda o,r:o.update(relocated_capture_sha256='0'*64),
                 lambda o,r:o['steps'][0].update(source_bytes_match=False),
                 lambda o,r:o.update(bda_after='0000'),
                 lambda o,r:o['steps'][1]['before'].update(rip=0),
                 lambda o,r:r.update(kernel_bytes_patched=1),
                 lambda o,r:r.update(security_bypass_applied=True),
                 lambda o,r:r['analysis']['first_fault'].update(gs_base=1),
                 lambda o,r:r.update(full_os_boot_verified=True)]
        for i,change in enumerate(changes):
            o,r=copy.deepcopy(obs),copy.deepcopy(report);change(o,r)
            with self.subTest(i=i):self.assertFalse(verify_observation(o,r)['passed'])
