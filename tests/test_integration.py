import copy
import json
from pathlib import Path
import struct
import unittest

from ps5lab.harness import sha256
from ps5lab.integration import verify_run

FIXTURE = Path(__file__).parent/'fixtures/integration'


def captured(label):
    p = FIXTURE/label
    read = lambda n: json.loads((p/n).read_text())
    return [read('report.json'), read('build.json'), read('validated-images.json'), read('profile.json'),
            (p/'mailbox.bin').read_bytes(), *((p/n).read_text() for n in
                ('debugcon.log','serial.log','qemu-trace.log','titania.log'))]


class BootIntegrationEvidenceTests(unittest.TestCase):
    def test_real_positive_and_fault_captures_are_source_bound_without_code_writes(self):
        for label, data in json.loads((FIXTURE/'provenance.json').read_text()).items():
            for name, digest in data['files'].items():
                self.assertEqual(sha256(FIXTURE/label/name), digest)
            self.assertTrue(verify_run(*captured(label))['passed'])
            commands = [r['send'] for r in json.loads((FIXTURE/label/'gdb-transcript.json').read_text()) if 'send' in r]
            self.assertIn('s', commands)
            self.assertTrue(any(c.startswith('Z1,') for c in commands))
            self.assertFalse(any(c.startswith(('M','X','P','G','Z0,')) for c in commands))

    def test_printed_entry_or_fault_cannot_replace_instruction_and_state_evidence(self):
        original = captured('positive')
        mutations = [
            ('wrong-loader-magic', lambda s: s[0]['entry_observation'][0]['before'].update(rax=0)),
            ('wrong-loader-address', lambda s: s[0]['entry_observation'][0]['before'].update(rip=0)),
            ('no-first-instruction', lambda s: s[0]['entry_observation'][1]['after'].update(rip=s[0]['entry_observation'][1]['before']['rip'])),
            ('breakpoint-changed-code', lambda s: s[0]['entry_observation'][1].update(after_bytes='cc')),
            ('wrong-relocation', lambda s: s[0]['entry_observation'][1].update(relocated_sha256='0'*64)),
            ('wrong-entry-stack', lambda s: s[0]['entry_observation'][1]['before'].update(rsp=0)),
            ('no-long-mode', lambda s: s[0]['entry_observation'][1].update(hmp_registers='CR3=0000000000080000')),
            ('missing-physical-uart', lambda s: s.__setitem__(8,'')),
            ('wrong-tsc', lambda s: s.__setitem__(4,s[4][:0x58]+struct.pack('<Q',0)+s[4][0x60:])),
        ]
        for label, mutate in mutations:
            sample = copy.deepcopy(original)
            mutate(sample)
            with self.subTest(label=label):
                self.assertFalse(verify_run(*sample)['passed'])
        sample = captured('fault')
        sample[4] = sample[4][:0x88]+struct.pack('<Q',1)+sample[4][0x90:]
        self.assertFalse(verify_run(*sample)['passed'])
