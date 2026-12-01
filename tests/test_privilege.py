import copy
import json
from pathlib import Path
import struct
import unittest

from ps5lab.harness import sha256
from ps5lab.privilege import decode, verify

FIXTURE = Path(__file__).parent/'fixtures/privilege'


def captured():
    return (decode((FIXTURE/'mailbox.bin').read_bytes(), (FIXTURE/'users.bin').read_bytes()),
            json.loads((FIXTURE/'build.json').read_text()), (FIXTURE/'qemu-trace.log').read_text(),
            (FIXTURE/'registers.log').read_text(), [(FIXTURE/f'tables{i}.bin').read_bytes() for i in range(3)])


class PrivilegeEvidenceTests(unittest.TestCase):
    def test_decoder_rejects_truncation_and_unidentified_data(self):
        for raw, users in ((b'', b''), (bytes(0x3000), bytes(0x2000)),
                           ((FIXTURE/'mailbox.bin').read_bytes(), bytes(0x1000))):
            with self.subTest(length=len(raw)), self.assertRaises(ValueError):
                decode(raw, users)

    def test_real_capture_has_provenance_and_matches_independent_sources(self):
        manifest = json.loads((FIXTURE/'provenance.json').read_text())
        for name, digest in manifest['files'].items():
            self.assertEqual(sha256(FIXTURE/name), digest, name)
        self.assertTrue(verify(*captured())['passed'])

    def test_pass_string_cannot_hide_bad_architecture_or_missing_evidence(self):
        original = captured()
        mutations = [
            ('changed-cpl-before-iret-fault', lambda s: s[0]['cpus'][0]['faults'][8].update(cs=0x23)),
            ('wrong-page-fault-address', lambda s: s[0]['cpus'][1]['faults'][5].update(cr2=0)),
            ('wrong-ist', lambda s: s[0]['cpus'][1]['faults'][9].update(entry_rsp=0x77f50)),
            ('shared-kernel-stack', lambda s: s[0]['cpus'][1].update(ktop=0x98000)),
            ('lost-user-register', lambda s: s[0]['cpus'][1]['contexts'][0].__setitem__(3, 0)),
            ('no-preemption', lambda s: s[0]['cpus'][0].update(restores=0)),
            ('cross-cpu-write', lambda s: s[0]['cpus'][1].update(kernel_marker=0)),
            ('missing-cpu-trace', lambda s: s.__setitem__(2, s[2].replace('CR3=0000000000190000', 'CR3=0000000000180000'))),
            ('missing-qmp-state', lambda s: s.__setitem__(3, 'RING:PASS')),
            ('writable-user-code', lambda s: s[4].__setitem__(0, s[4][0][:0x3000]+struct.pack('<Q', 0x400007)+s[4][0][0x3008:])),
        ]
        for label, mutate in mutations:
            sample = list(copy.deepcopy(original))
            mutate(sample)
            with self.subTest(label=label):
                self.assertFalse(verify(*sample)['passed'])
